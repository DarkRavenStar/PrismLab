// source/scene/tests/scene_tests.cpp
// Scene tests: hierarchy, propagation against a recursive reference, determinism, destroy cascade, selection, extraction.
#include <cstring>
#include <string>
#include <vector>

#include <jobs/jobs.h>
#include <render/mesh.h>
#include <render/scene.h>
#include <scene/scene.h>
#include <scene/systems.h>
#include <test/test.h>

using namespace scene;

namespace
{
// ------------------------------------------------------------------------------------------------ helpers
constexpr u32 LCG_MULTIPLIER = 1664525u;  // Numerical Recipes LCG
constexpr u32 LCG_INCREMENT = 1013904223u;
constexpr u32 LCG_FRACTION_SHIFT = 8;  // keep the top 24 bits: exactly representable in an f32
constexpr f32 LCG_FRACTION_SCALE = 1.0f / 16777216.0f;  // 2^-24
constexpr f32 FRAME_SECONDS = 1.0f / 60.0f;

struct Random
{
    u32 m_State = 1;
};

u32 NextU32(Random& random)
{
    random.m_State = random.m_State * LCG_MULTIPLIER + LCG_INCREMENT;
    return random.m_State;
}

// Uniform in [lo, hi).
f32 NextF32(Random& random, f32 lo, f32 hi)
{
    return lo + (hi - lo) * static_cast<f32>(NextU32(random) >> LCG_FRACTION_SHIFT) * LCG_FRACTION_SCALE;
}

Transform RandomTransform(Random& random)
{
    Transform t;
    t.m_Position = { NextF32(random, -5.0f, 5.0f), NextF32(random, -5.0f, 5.0f), NextF32(random, -5.0f, 5.0f) };
    const render::Vec3 axis =
        render::Normalize({ NextF32(random, -1.0f, 1.0f), NextF32(random, 0.1f, 1.0f), NextF32(random, -1.0f, 1.0f) });
    t.m_Rotation = QuatFromAxisAngle(axis, NextF32(random, -render::PI, render::PI));
    const f32 s = NextF32(random, 0.5f, 1.5f);
    t.m_Scale = { s, s * 0.9f, s * 1.1f };
    return t;
}

// The test's own copy of the tree: parent position (-1 = root) and local transform per created object.
struct TreeModel
{
    std::vector<entities::EntityHandle> m_Handles;
    std::vector<i32> m_Parent;
    std::vector<Transform> m_Local;
    std::vector<u8> m_Alive;
};

// Random tree of `count` objects, at most `maxDepth` levels; each new object picks a random earlier one as parent
// (or none). With `mesh` set, every object is a mesh object.
TreeModel BuildRandomTree(
    Scene& scene,
    u32 count,
    u32 maxDepth,
    u32 seed,
    render::MeshHandle mesh = {},
    render::MaterialHandle material = {}
)
{
    constexpr u32 ROOT_ONE_IN = 8;  // about one object in eight is a root
    TreeModel model;
    std::vector<u32> depth;
    Random random{ seed };
    for (u32 i = 0; i < count; ++i)
    {
        i32 parent = -1;
        if (i > 0 && NextU32(random) % ROOT_ONE_IN != 0)
        {
            const i32 candidate = static_cast<i32>(NextU32(random) % i);
            if (depth[static_cast<u32>(candidate)] + 1 < maxDepth)
            {
                parent = candidate;
            }
        }
        ObjectDesc desc;
        desc.m_Local = RandomTransform(random);
        desc.m_Parent = parent >= 0 ? model.m_Handles[static_cast<u32>(parent)] : entities::INVALID_ENTITY;
        desc.m_Mesh = mesh;
        desc.m_Material = material;
        model.m_Handles.push_back(CreateObject(scene, desc));
        model.m_Parent.push_back(parent);
        model.m_Local.push_back(desc.m_Local);
        model.m_Alive.push_back(1);
        depth.push_back(parent >= 0 ? depth[static_cast<u32>(parent)] + 1 : 0);
    }
    return model;
}

// The naive reference: world(i) = world(parent(i)) * local(i), recursively, no dirty flags, no entity store.
render::Affine ReferenceWorld(const TreeModel& model, u32 i)
{
    const render::Affine local = LocalMatrix(model.m_Local[i]);
    if (model.m_Parent[i] < 0)
    {
        return local;
    }
    return MultiplyAffine(ReferenceWorld(model, static_cast<u32>(model.m_Parent[i])), local);
}

bool SameBits(const render::Affine& a, const render::Affine& b)
{
    return std::memcmp(a.m_V, b.m_V, sizeof(a.m_V)) == 0;
}

u32 CountMismatches(Scene& scene, const TreeModel& model)
{
    u32 mismatches = 0;
    for (u32 i = 0; i < model.m_Handles.size(); ++i)
    {
        if (model.m_Alive[i] == 0)
        {
            continue;
        }
        const render::Affine* world = GetWorldTransform(scene, model.m_Handles[i]);
        if (world == nullptr || !SameBits(*world, ReferenceWorld(model, i)))
        {
            ++mismatches;
        }
    }
    return mismatches;
}

ObjectDesc At(entities::EntityHandle parent, f32 x)
{
    ObjectDesc desc;
    desc.m_Parent = parent;
    desc.m_Local.m_Position = { x, 0.0f, 0.0f };
    return desc;
}

// ------------------------------------------------------------------------------------------------ hierarchy
TEST_CASE(SceneHierarchyDepth)
{
    jobs::JobSystem jobs(0);
    Scene scene(jobs);
    const entities::EntityHandle root = CreateObject(scene, At(entities::INVALID_ENTITY, 1.0f));
    const entities::EntityHandle child = CreateObject(scene, At(root, 1.0f));
    const entities::EntityHandle grandchild = CreateObject(scene, At(child, 1.0f));
    const entities::EntityHandle other = CreateObject(scene, At(entities::INVALID_ENTITY, 0.0f));
    TEST_CHECK(GetDepth(scene, root) == 0);
    TEST_CHECK(GetDepth(scene, child) == 1);
    TEST_CHECK(GetDepth(scene, grandchild) == 2);
    TEST_CHECK(GetParent(scene, grandchild) == child);

    // Reparent the middle node under `other` -> `root`: the whole subtree goes one level deeper.
    TEST_CHECK(SetParent(scene, other, root) == SceneResult::OK);
    TEST_CHECK(SetParent(scene, child, other) == SceneResult::OK);
    TEST_CHECK(GetDepth(scene, child) == 2);
    TEST_CHECK(GetDepth(scene, grandchild) == 3);
    Update(scene, FRAME_SECONDS);
    // root (x 1) -> other (x 0) -> child (x 1) -> grandchild (x 1): world x = 3.
    const render::Affine* world = GetWorldTransform(scene, grandchild);
    TEST_REQUIRE(world != nullptr);
    TEST_CHECK(world->m_V[3] == 3.0f);
    // Back to a root.
    TEST_CHECK(SetParent(scene, child, entities::INVALID_ENTITY) == SceneResult::OK);
    TEST_CHECK(GetDepth(scene, grandchild) == 1);
    Update(scene, FRAME_SECONDS);
    TEST_CHECK(GetWorldTransform(scene, grandchild)->m_V[3] == 2.0f);
}

TEST_CASE(ScenePropagationMatchesRecursiveReference)
{
    constexpr u32 OBJECTS = 3000;
    constexpr u32 MAX_DEPTH = 12;
    constexpr u32 MOVED_ONE_IN = 7;
    jobs::JobSystem jobs(4);
    Scene scene(jobs);
    TreeModel model = BuildRandomTree(scene, OBJECTS, MAX_DEPTH, 7);
    Update(scene, FRAME_SECONDS);
    TEST_CHECK(CountMismatches(scene, model) == 0);

    // Change some locals: dirty skipping must still give the reference result everywhere.
    Random random{ 99 };
    for (u32 i = 0; i < OBJECTS; i += MOVED_ONE_IN)
    {
        model.m_Local[i] = RandomTransform(random);
        TEST_CHECK(SetLocalTransform(scene, model.m_Handles[i], model.m_Local[i]) == SceneResult::OK);
    }
    Update(scene, FRAME_SECONDS);
    TEST_CHECK(CountMismatches(scene, model) == 0);
    // An idle frame changes nothing.
    const u64 before = WorldChecksum(scene);
    Update(scene, FRAME_SECONDS);
    TEST_CHECK(WorldChecksum(scene) == before);
    TEST_CHECK(CountMismatches(scene, model) == 0);
}

// Same scene, same edits, 0 / 8 / 27 workers: identical world matrices (one checksum).
u64 RunDeterminismScene(u32 workers)
{
    constexpr u32 OBJECTS = 5000;
    constexpr u32 MAX_DEPTH = 10;
    constexpr u32 FRAMES = 12;
    constexpr u32 EDITS_PER_FRAME = 300;
    jobs::JobSystem jobs(workers);
    Scene scene(jobs);
    TreeModel model = BuildRandomTree(scene, OBJECTS, MAX_DEPTH, 1234);
    Random random{ 4321 };
    for (u32 frame = 0; frame < FRAMES; ++frame)
    {
        for (u32 e = 0; e < EDITS_PER_FRAME; ++e)
        {
            const u32 i = NextU32(random) % OBJECTS;
            if (model.m_Alive[i] != 0)
            {
                model.m_Local[i] = RandomTransform(random);
                SetLocalTransform(scene, model.m_Handles[i], model.m_Local[i]);
            }
        }
        if (frame == FRAMES / 2)
        {
            Destroy(scene, model.m_Handles[NextU32(random) % OBJECTS]);
        }
        Update(scene, FRAME_SECONDS);
    }
    return WorldChecksum(scene);
}

TEST_CASE(SceneDeterministicAcrossWorkerCounts)
{
    const u64 inlineRun = RunDeterminismScene(0);
    TEST_CHECK(RunDeterminismScene(8) == inlineRun);
    TEST_CHECK(RunDeterminismScene(27) == inlineRun);
}

// ------------------------------------------------------------------------------------------------ destroy, reparent
TEST_CASE(SceneDestroyCascadesToTheSubtree)
{
    jobs::JobSystem jobs(2);
    Scene scene(jobs);
    const entities::EntityHandle root = CreateObject(scene, At(entities::INVALID_ENTITY, 0.0f));
    const entities::EntityHandle a = CreateObject(scene, At(root, 1.0f));
    const entities::EntityHandle a1 = CreateObject(scene, At(a, 1.0f));
    const entities::EntityHandle a2 = CreateObject(scene, At(a, 2.0f));
    const entities::EntityHandle a11 = CreateObject(scene, At(a1, 1.0f));
    const entities::EntityHandle b = CreateObject(scene, At(root, 3.0f));
    Update(scene, FRAME_SECONDS);
    TEST_CHECK(ObjectCount(scene) == 6);

    Destroy(scene, a);
    TEST_CHECK(IsAlive(scene, a));  // deferred: still alive until the next Update's sync point
    Update(scene, FRAME_SECONDS);
    TEST_CHECK(!IsAlive(scene, a));
    TEST_CHECK(!IsAlive(scene, a1));
    TEST_CHECK(!IsAlive(scene, a2));
    TEST_CHECK(!IsAlive(scene, a11));
    TEST_CHECK(IsAlive(scene, root));
    TEST_CHECK(IsAlive(scene, b));
    TEST_CHECK(ObjectCount(scene) == 2);
    // Destroying something already gone (or twice) is harmless.
    Destroy(scene, a);
    Destroy(scene, root);
    Destroy(scene, root);
    Update(scene, FRAME_SECONDS);
    TEST_CHECK(ObjectCount(scene) == 0);
}

TEST_CASE(SceneReparentAndDestroyOrder)
{
    jobs::JobSystem jobs(0);
    Scene scene(jobs);
    const entities::EntityHandle doomed = CreateObject(scene, At(entities::INVALID_ENTITY, 0.0f));
    const entities::EntityHandle keep = CreateObject(scene, At(entities::INVALID_ENTITY, 10.0f));
    const entities::EntityHandle movedOut = CreateObject(scene, At(doomed, 1.0f));
    const entities::EntityHandle movedIn = CreateObject(scene, At(keep, 1.0f));
    Update(scene, FRAME_SECONDS);

    // Destroy first, reparent after (same frame): the reparent wins for movedOut, which survives under keep;
    // movedIn moves into the doomed subtree and goes with it.
    Destroy(scene, doomed);
    TEST_CHECK(SetParent(scene, movedOut, keep) == SceneResult::OK);
    TEST_CHECK(SetParent(scene, movedIn, doomed) == SceneResult::OK);
    Update(scene, FRAME_SECONDS);
    TEST_CHECK(!IsAlive(scene, doomed));
    TEST_CHECK(!IsAlive(scene, movedIn));
    TEST_CHECK(IsAlive(scene, movedOut));
    TEST_CHECK(GetParent(scene, movedOut) == keep);
    TEST_CHECK(GetWorldTransform(scene, movedOut)->m_V[3] == 11.0f);

    // No dangling Parent anywhere.
    const u32 objects = ObjectCount(scene);
    TEST_CHECK(objects == 2);
    TEST_CHECK(!entities::IsValid(GetParent(scene, keep)));
}

TEST_CASE(SceneReparentRefusesCyclesAndDepth)
{
    jobs::JobSystem jobs(0);
    Scene scene(jobs);
    const entities::EntityHandle root = CreateObject(scene, At(entities::INVALID_ENTITY, 0.0f));
    const entities::EntityHandle child = CreateObject(scene, At(root, 1.0f));
    const entities::EntityHandle grandchild = CreateObject(scene, At(child, 1.0f));
    TEST_CHECK(SetParent(scene, root, grandchild) == SceneResult::CYCLE);
    TEST_CHECK(SetParent(scene, root, child) == SceneResult::CYCLE);
    TEST_CHECK(SetParent(scene, child, child) == SceneResult::SELF_PARENT);
    TEST_CHECK(GetParent(scene, root) == entities::INVALID_ENTITY);  // refused calls change nothing
    TEST_CHECK(GetDepth(scene, grandchild) == 2);

    // A chain of MAX_HIERARCHY_DEPTH levels is the limit: creation and reparenting both refuse to go deeper.
    std::vector<entities::EntityHandle> chain{ CreateObject(scene, At(entities::INVALID_ENTITY, 0.0f)) };
    for (u32 level = 1; level < MAX_HIERARCHY_DEPTH; ++level)
    {
        chain.push_back(CreateObject(scene, At(chain.back(), 0.0f)));
        TEST_CHECK(entities::IsValid(chain.back()));
    }
    TEST_CHECK(GetDepth(scene, chain.back()) == MAX_HIERARCHY_DEPTH - 1);
    TEST_CHECK(!entities::IsValid(CreateObject(scene, At(chain.back(), 0.0f))));
    TEST_CHECK(SetParent(scene, root, chain.back()) == SceneResult::TOO_DEEP);
    TEST_CHECK(SetParent(scene, child, chain[MAX_HIERARCHY_DEPTH - 2]) == SceneResult::TOO_DEEP);  // child has 1 below
    TEST_CHECK(SetParent(scene, grandchild, chain[MAX_HIERARCHY_DEPTH - 2]) == SceneResult::OK);
    Update(scene, FRAME_SECONDS);
    TEST_CHECK(GetDepth(scene, grandchild) == MAX_HIERARCHY_DEPTH - 1);
}

TEST_CASE(SceneStaleHandlesAreDetected)
{
    jobs::JobSystem jobs(0);
    Scene scene(jobs);
    const entities::EntityHandle first = CreateObject(scene, At(entities::INVALID_ENTITY, 0.0f));
    Update(scene, FRAME_SECONDS);
    Destroy(scene, first);
    Update(scene, FRAME_SECONDS);
    TEST_CHECK(!IsAlive(scene, first));
    TEST_CHECK(GetWorldTransform(scene, first) == nullptr);
    TEST_CHECK(SetLocalTransform(scene, first, Transform{}) == SceneResult::STALE_HANDLE);
    TEST_CHECK(SetParent(scene, first, entities::INVALID_ENTITY) == SceneResult::STALE_HANDLE);
    // The slot is reused by the next entity; the old handle stays stale (generation check).
    const entities::EntityHandle second = CreateObject(scene, At(entities::INVALID_ENTITY, 0.0f));
    TEST_CHECK(second.m_Index == first.m_Index);
    TEST_CHECK(second.m_Generation != first.m_Generation);
    TEST_CHECK(IsAlive(scene, second));
    TEST_CHECK(!IsAlive(scene, first));
    TEST_CHECK(!entities::IsValid(CreateObject(scene, At(first, 0.0f))));  // a stale parent is refused
}

// ------------------------------------------------------------------------------------------------ selection
TEST_CASE(SceneSelectionAndHoverTags)
{
    jobs::JobSystem jobs(0);
    Scene scene(jobs);
    const entities::EntityHandle a = CreateObject(scene, At(entities::INVALID_ENTITY, 0.0f));
    const entities::EntityHandle b = CreateLight(scene, At(entities::INVALID_ENTITY, 1.0f), Light{ .m_Kind = LightKind::SPOT });
    const entities::EntityHandle c = CreateCamera(scene, At(entities::INVALID_ENTITY, 2.0f), Camera{});
    const entities::EntityHandle d = CreateProbe(scene, At(entities::INVALID_ENTITY, 3.0f), Probe{});
    SetSelected(scene, c, true);
    SetSelected(scene, a, true);
    TEST_CHECK(IsSelected(scene, a));
    TEST_CHECK(!IsSelected(scene, b));
    std::vector<entities::EntityHandle> selection;
    CollectSelection(scene, selection);
    TEST_REQUIRE(selection.size() == 2);
    TEST_CHECK(selection[0] == a);  // entity-index order, not selection order
    TEST_CHECK(selection[1] == c);
    SetSelected(scene, a, false);
    TEST_CHECK(!IsSelected(scene, a));
    ClearSelection(scene);
    CollectSelection(scene, selection);
    TEST_CHECK(selection.empty());

    TEST_CHECK(ApplyPickResult(scene, { .m_Entity = b, .m_Distance = 4.0f }));
    TEST_CHECK(IsHovered(scene, b));
    TEST_CHECK(!ApplyPickResult(scene, { .m_Entity = b }));  // same entity: no change
    TEST_CHECK(ApplyPickResult(scene, { .m_Entity = d }));
    TEST_CHECK(!IsHovered(scene, b));
    TEST_CHECK(IsHovered(scene, d));
    TEST_CHECK(ApplyPickResult(scene, {}));  // empty pick clears the hover
    TEST_CHECK(!IsHovered(scene, d));
    // Hover of an entity that gets destroyed: the next pick does not touch the dead handle.
    TEST_CHECK(ApplyPickResult(scene, { .m_Entity = c }));
    Destroy(scene, c);
    Update(scene, FRAME_SECONDS);
    TEST_CHECK(ApplyPickResult(scene, { .m_Entity = a }));
    TEST_CHECK(IsHovered(scene, a));
    // Tags are structural: the objects kept their data across the archetype moves.
    TEST_CHECK(GetWorldTransform(scene, b)->m_V[3] == 1.0f);
}

// ------------------------------------------------------------------------------------------------ extraction
bool SameTable(const render::InstanceTable& a, const render::InstanceTable& b)
{
    if (render::InstanceRowCount(a) != render::InstanceRowCount(b) || a.m_FreeRows != b.m_FreeRows ||
        a.m_Dirty.m_Bits != b.m_Dirty.m_Bits || a.m_BoundsX != b.m_BoundsX || a.m_BoundsY != b.m_BoundsY ||
        a.m_BoundsZ != b.m_BoundsZ || a.m_BoundsRadius != b.m_BoundsRadius || a.m_PassMask != b.m_PassMask ||
        a.m_Mesh != b.m_Mesh || a.m_Material != b.m_Material)
    {
        return false;
    }
    const u32 rows = render::InstanceRowCount(a);
    std::vector<render::InstanceGpu> gpuA(rows);
    std::vector<render::InstanceGpu> gpuB(rows);
    render::PackInstancesGpu(a, { 0, rows }, gpuA.data());
    render::PackInstancesGpu(b, { 0, rows }, gpuB.data());
    return std::memcmp(gpuA.data(), gpuB.data(), rows * sizeof(render::InstanceGpu)) == 0;
}

TEST_CASE(SceneExtractionMatchesTheDodTable)
{
    constexpr u32 OBJECTS = 1500;
    constexpr u32 MAX_DEPTH = 6;
    constexpr u32 MOVED_ROOT = 0;  // object 0 is always a root
    constexpr u32 RETARGETED = 5;
    jobs::JobSystem jobs(8);
    render::MeshTable meshes = render::CreateMeshTable();
    render::MaterialTable materials = render::CreateMaterialTable();
    const render::MeshHandle cube = render::AddMesh(meshes, render::MakeMesh(render::MeshShape::CUBE));
    const render::MeshHandle sphere = render::AddMesh(meshes, render::MakeMesh(render::MeshShape::SPHERE));
    const render::MaterialHandle red = render::AddMaterial(materials, { .m_BaseColor = { 1.0f, 0.0f, 0.0f } });
    const render::MaterialHandle blue = render::AddMaterial(materials, { .m_BaseColor = { 0.0f, 0.0f, 1.0f } });

    Scene scene(jobs);
    render::InstanceTable extracted;
    AttachRenderTables(scene, &extracted, &meshes);
    TreeModel model = BuildRandomTree(scene, OBJECTS, MAX_DEPTH, 555, cube, red);
    Update(scene, FRAME_SECONDS);
    TEST_CHECK(GetExtractStats(scene).m_Added == OBJECTS);

    // The DOD path for the same scene: AddInstance by hand, in creation order, with the reference world matrices.
    render::InstanceTable reference;
    std::vector<u32> rows(OBJECTS);
    for (u32 i = 0; i < OBJECTS; ++i)
    {
        rows[i] = render::AddInstance
        (
            reference,
            meshes,
            { .m_Mesh = cube, .m_Material = red, .m_WorldFromLocal = ReferenceWorld(model, i) }
        );
        TEST_CHECK(GetRenderRow(scene, model.m_Handles[i]) == rows[i]);
    }
    TEST_CHECK(SameTable(extracted, reference));

    // Frame 2: move a root, retarget one object, destroy one subtree.
    render::ClearDirty(extracted.m_Dirty);
    render::ClearDirty(reference.m_Dirty);
    model.m_Local[MOVED_ROOT].m_Position.m_X += 2.0f;
    SetLocalTransform(scene, model.m_Handles[MOVED_ROOT], model.m_Local[MOVED_ROOT]);
    u32 destroyedRoot = OBJECTS / 2;
    while (model.m_Parent[destroyedRoot] < 0)
    {
        ++destroyedRoot;  // a non-root, so the root survives
    }
    Destroy(scene, model.m_Handles[destroyedRoot]);
    TEST_CHECK
    (
        SetRenderable(scene, model.m_Handles[RETARGETED], sphere, blue, render::PassBit(render::PassKind::FORWARD)) ==
        SceneResult::OK
    );
    Update(scene, FRAME_SECONDS);

    // Mirror it on the DOD table in the order the extraction documents (systems.cpp, ExtractRenderInstancesSystem).
    auto inside = [&](u32 i, u32 ancestor)
    {
        for (i32 up = static_cast<i32>(i); up >= 0; up = model.m_Parent[static_cast<u32>(up)])
        {
            if (static_cast<u32>(up) == ancestor)
            {
                return true;
            }
        }
        return false;
    };
    for (u32 i = 0; i < OBJECTS; ++i)
    {
        if (inside(i, destroyedRoot))
        {
            model.m_Alive[i] = 0;
            render::RemoveInstance(reference, rows[i]);  // 1. destroyed rows, entity-index order
        }
    }
    const bool retargetedAlive = model.m_Alive[RETARGETED] != 0;
    if (retargetedAlive)
    {
        render::RemoveInstance(reference, rows[RETARGETED]);  // 2. changed renderable
    }
    for (u32 i = 0; i < OBJECTS; ++i)
    {
        if (model.m_Alive[i] != 0 && i != RETARGETED && inside(i, MOVED_ROOT))
        {
            render::SetTransform(reference, meshes, rows[i], ReferenceWorld(model, i));  // 3. moved
        }
    }
    if (retargetedAlive)
    {
        rows[RETARGETED] = render::AddInstance
        (
            reference,
            meshes,
            { .m_Mesh = sphere, .m_Material = blue, .m_WorldFromLocal = ReferenceWorld(model, RETARGETED) }
        );  // 4. new rows
    }
    TEST_CHECK(SameTable(extracted, reference));
    TEST_CHECK(CountMismatches(scene, model) == 0);
    TEST_CHECK(render::LiveInstanceCount(extracted) == ObjectCount(scene));

    render::DestroyMaterialTable(materials);
    render::DestroyMeshTable(meshes);
}

// ------------------------------------------------------------------------------------------------ schedule
// Changed-only propagation: after the scene settles an idle frame re-extracts nothing, moving one root recomposes
// exactly its chain, and the result equals the same edits with every level running every frame.
TEST_CASE(SceneChangedOnlyPropagationTouchesOnlyTheMovedSubtree)
{
    constexpr u32 CHAINS = 40;
    constexpr u32 CHAIN_LENGTH = 5;
    constexpr u32 FRAMES = 6;
    jobs::JobSystem jobs(8);
    render::MeshTable meshes = render::CreateMeshTable();
    render::MaterialTable materials = render::CreateMaterialTable();
    const render::MeshHandle cube = render::AddMesh(meshes, render::MakeMesh(render::MeshShape::CUBE));
    const render::MaterialHandle red = render::AddMaterial(materials, {});

    Scene changedOnly(jobs);
    Scene everyLevel(jobs);
    entities::GetResource<PropagationLevels>(everyLevel.m_World).m_ChangedOnly = false;
    render::InstanceTable tableA;
    render::InstanceTable tableB;
    AttachRenderTables(changedOnly, &tableA, &meshes);
    AttachRenderTables(everyLevel, &tableB, &meshes);
    std::vector<entities::EntityHandle> rootsA;
    std::vector<entities::EntityHandle> rootsB;
    for (Scene* scene : { &changedOnly, &everyLevel })
    {
        std::vector<entities::EntityHandle>& roots = scene == &changedOnly ? rootsA : rootsB;
        std::vector<entities::EntityHandle> previous(CHAINS, entities::INVALID_ENTITY);
        for (u32 level = 0; level < CHAIN_LENGTH; ++level)
        {
            for (u32 chain = 0; chain < CHAINS; ++chain)
            {
                ObjectDesc desc;
                desc.m_Parent = previous[chain];
                desc.m_Local.m_Position = { static_cast<f32>(chain), 1.0f, 0.0f };
                desc.m_Mesh = cube;
                desc.m_Material = red;
                previous[chain] = CreateObject(*scene, desc);
                if (level == 0)
                {
                    roots.push_back(previous[chain]);
                }
            }
        }
    }
    Update(changedOnly, FRAME_SECONDS);
    Update(everyLevel, FRAME_SECONDS);
    Update(changedOnly, FRAME_SECONDS);  // flags of the first frame are cleared by this one
    Update(everyLevel, FRAME_SECONDS);
    Update(changedOnly, FRAME_SECONDS);
    TEST_CHECK(GetExtractStats(changedOnly).m_Updated == 0);
    TEST_CHECK(WorldChecksum(changedOnly) == WorldChecksum(everyLevel));

    for (u32 frame = 0; frame < FRAMES; ++frame)
    {
        const u32 moved = (frame * 7) % CHAINS;
        Transform local;
        local.m_Position = { static_cast<f32>(moved), 2.0f + static_cast<f32>(frame), 0.5f };
        SetLocalTransform(changedOnly, rootsA[moved], local);
        SetLocalTransform(everyLevel, rootsB[moved], local);
        Update(changedOnly, FRAME_SECONDS);
        Update(everyLevel, FRAME_SECONDS);
        TEST_CHECK(GetExtractStats(changedOnly).m_Updated == CHAIN_LENGTH);  // exactly the moved root's chain
        TEST_CHECK(WorldChecksum(changedOnly) == WorldChecksum(everyLevel));
        Update(changedOnly, FRAME_SECONDS);
        Update(everyLevel, FRAME_SECONDS);
        TEST_CHECK(GetExtractStats(changedOnly).m_Updated == 0);  // the next frame is idle again
    }

    // A new object reparented to another chain is picked up by the skipped levels too.
    const entities::EntityHandle child =
        CreateObject(changedOnly, { .m_Parent = rootsA[3], .m_Mesh = cube, .m_Material = red });
    const entities::EntityHandle child2 =
        CreateObject(everyLevel, { .m_Parent = rootsB[3], .m_Mesh = cube, .m_Material = red });
    TEST_CHECK(SetParent(changedOnly, child, rootsA[9]) == SceneResult::OK);
    TEST_CHECK(SetParent(everyLevel, child2, rootsB[9]) == SceneResult::OK);
    Update(changedOnly, FRAME_SECONDS);
    Update(everyLevel, FRAME_SECONDS);
    TEST_CHECK(WorldChecksum(changedOnly) == WorldChecksum(everyLevel));

    render::DestroyMaterialTable(materials);
    render::DestroyMeshTable(meshes);
}

TEST_CASE(SceneScheduleAccessIsValidated)
{
    jobs::JobSystem jobs(8);
    Scene scene(jobs);
    BuildRandomTree(scene, 2000, 8, 77);
    entities::Schedule& schedule = entities::GetSchedule(scene.m_World);
    schedule.m_Debug.m_ValidateAccess = true;
    schedule.Build();
    std::vector<std::string> races;
    TEST_CHECK(schedule.StaticRaceCheck(&races) == 0);
    // The level chain comes from declared access alone: the edges name the components that order them.
    const std::string description = schedule.DescribeSchedule();
    TEST_CHECK(description.find("WorldTransform") != std::string::npos);
    TEST_CHECK(description.find("ParentWorld") != std::string::npos);
    TEST_CHECK(schedule.Find("scene::Gather L1") != nullptr);
    TEST_CHECK(schedule.Find("scene::Compose L31") != nullptr);
    for (u32 frame = 0; frame < 4; ++frame)
    {
        Update(scene, FRAME_SECONDS);
    }
    TEST_CHECK(schedule.RuntimeConflicts() == 0);

    // Dropping the edge between a level and the next one is a race the static check finds.
    schedule.InjectRace("scene::Compose L1", "scene::Gather L2");
    schedule.Build();
    TEST_CHECK(schedule.StaticRaceCheck() > 0);
    schedule.ClearInjectedRaces();
    schedule.Build();
    TEST_CHECK(schedule.StaticRaceCheck() == 0);
}
}  // namespace
