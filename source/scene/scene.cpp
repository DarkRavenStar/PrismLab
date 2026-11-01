// source/scene/scene.cpp
// The Scene facade: creation, reparenting, destroy requests, selection, render attachment and Update.
#include "scene.h"

#include <algorithm>

#include <core/hash.h>
#include <profile/profile.h>

#include "systems.h"

namespace scene
{
namespace
{
constexpr u32 NO_NODE = ~0u;

// ------------------------------------------------------------------------------------------------ data access by handle
// Outside a frame the facade reads and writes components directly (the entity table maps a handle to its archetype
// row). Only between frames: never while RunFrame runs. nullptr for a dead handle, an entity whose data is still in the
// setup buffer, or a missing component.
const entities::Archetype* ArchetypeOf(Scene& scene, entities::EntityHandle entity)
{
    const entities::EntityTable& entities = scene.m_World.m_Core.m_Entities;
    if (!entities.IsAlive(entity))
    {
        return nullptr;
    }
    const entities::EntityRecord& record = entities[entity.m_Index];
    if (record.m_Archetype == entities::INVALID_ARCHETYPE)
    {
        return nullptr;
    }
    return scene.m_World.m_Core.m_Archetypes.Get(record.m_Archetype);
}

template <class T>
T* Find(Scene& scene, entities::EntityHandle entity)
{
    const entities::Archetype* archetype = ArchetypeOf(scene, entity);
    if (archetype == nullptr)
    {
        return nullptr;
    }
    void* column = entities::ArchetypeColumnFor(*archetype, entities::ComponentId<T>());
    if (column == nullptr)
    {
        return nullptr;
    }
    return static_cast<T*>(column) + scene.m_World.m_Core.m_Entities[entity.m_Index].m_Row;
}

template <class T>
bool HasTag(Scene& scene, entities::EntityHandle entity)
{
    const entities::Archetype* archetype = ArchetypeOf(scene, entity);
    return archetype != nullptr && entities::ArchetypeHas(*archetype, entities::ComponentIndex<T>());
}

bool IsPending(Scene& scene, entities::EntityHandle entity)
{
    const entities::EntityTable& entities = scene.m_World.m_Core.m_Entities;
    return entities.IsAlive(entity) && entities[entity.m_Index].m_Archetype == entities::INVALID_ARCHETYPE;
}

entities::Query<entities::Def<entities::Read<Parent>>> ObjectQuery(Scene& scene)
{
    return entities::Query<entities::Def<entities::Read<Parent>>>(&scene.m_World.m_Core, scene.m_ObjectQuery);
}

// Tells the propagation systems that level `depth` has an object with a dirty local transform (see PropagationLevels).
void MarkLevelDirty(Scene& scene, u32 depth)
{
    entities::GetResource<PropagationLevels>(scene.m_World).m_PendingDirty[depth] = 1;
}

// ------------------------------------------------------------------------------------------------ creation
// Reserves the entity id now (EntityTable::Create, the same pattern engine/graph's entity store variant uses) and records the
// components into the setup buffer; the setup flush moves the entity into its archetype. Depth comes from the parent,
// whose data must therefore be flushed: creating a tree breadth-first costs one flush per level.
entities::EntityHandle CreateBase(Scene& scene, const ObjectDesc& desc, entities::CommandBuffer*& commandsOut)
{
    u32 depth = 0;
    if (entities::IsValid(desc.m_Parent))
    {
        if (IsPending(scene, desc.m_Parent))
        {
            ApplyPending(scene);
        }
        const Depth* parentDepth = Find<Depth>(scene, desc.m_Parent);
        if (parentDepth == nullptr)
        {
            return entities::INVALID_ENTITY;
        }
        depth = parentDepth->m_Value + 1;
        if (depth >= MAX_HIERARCHY_DEPTH)
        {
            return entities::INVALID_ENTITY;
        }
    }
    const entities::EntityHandle entity = scene.m_World.m_Core.m_Entities.Create();
    entities::CommandBuffer& commands = entities::SetupCommands(scene.m_World);
    commands.Add(entity, desc.m_Local);
    commands.Add(entity, WorldTransform{});
    commands.Add(entity, Parent{ desc.m_Parent });
    commands.Add(entity, Depth{ depth });
    commands.Add(entity, ParentWorld{});
    commands.Add(entity, TransformState{});
    MarkLevelDirty(scene, depth);
    commands.Add(entity, NameHash{ desc.m_NameHash });
    AddLevelTag(commands, entity, depth);
    if (!core::HandleIsNull(desc.m_Mesh))
    {
        commands.Add(entity, MeshRef{ desc.m_Mesh, desc.m_PassMask });
        commands.Add(entity, MaterialRef{ desc.m_Material });
        commands.Add(entity, RenderRow{});
    }
    commandsOut = &commands;
    return entity;
}

// Every scene object's (entity index -> parent index) table and a CSR child index, for subtree walks outside frames.
struct HierarchyIndex
{
    std::vector<entities::EntityHandle> m_Handle;  // by entity index; INVALID_ENTITY = not a scene object
    std::vector<u32> m_ChildStart;  // children of index i: m_Children[m_ChildStart[i] .. m_ChildStart[i + 1])
    std::vector<u32> m_Children;  // entity indices
};

HierarchyIndex BuildHierarchyIndex(Scene& scene)
{
    HierarchyIndex index;
    const u32 limit = scene.m_World.m_Core.m_Entities.Capacity();
    index.m_Handle.assign(limit, entities::INVALID_ENTITY);
    std::vector<u32> parentOf(limit, NO_NODE);
    index.m_ChildStart.assign(limit + 1, 0);
    ObjectQuery(scene).ForEach
    (
        [&](auto entity)
        {
            const u32 i = entity.Handle().m_Index;
            index.m_Handle[i] = entity.Handle();
            const entities::EntityHandle parent = entity.template Get<Parent>().m_Entity;
            if (entities::IsValid(parent))
            {
                parentOf[i] = parent.m_Index;
                ++index.m_ChildStart[parent.m_Index + 1];
            }
        }
    );
    for (u32 i = 0; i < limit; ++i)
    {
        index.m_ChildStart[i + 1] += index.m_ChildStart[i];
    }
    index.m_Children.resize(index.m_ChildStart[limit]);
    std::vector<u32> fill(index.m_ChildStart.begin(), index.m_ChildStart.end() - 1);
    for (u32 i = 0; i < limit; ++i)
    {
        if (parentOf[i] != NO_NODE)
        {
            index.m_Children[fill[parentOf[i]]++] = i;
        }
    }
    return index;
}
}  // namespace

// ------------------------------------------------------------------------------------------------ the scene
Scene::Scene(jobs::JobSystem& jobs)
    : m_World(jobs)
{
    RegisterSceneSystems(m_World);
    entities::ComponentBitset required;
    required.set(entities::ComponentIndex<Parent>());
    m_ObjectQuery = m_World.m_Core.RegisterQuery(required, {}, "scene objects");
}

void ApplyPending(Scene& scene)
{
    if (!entities::SetupCommands(scene.m_World).Empty())
    {
        PROFILE_ZONE("scene::ApplyPending");
        entities::FlushSetup(scene.m_World);
    }
}

// ------------------------------------------------------------------------------------------------ objects
entities::EntityHandle CreateObject(Scene& scene, const ObjectDesc& desc)
{
    entities::CommandBuffer* commands = nullptr;
    return CreateBase(scene, desc, commands);
}

entities::EntityHandle CreateLight(Scene& scene, const ObjectDesc& desc, const Light& light)
{
    entities::CommandBuffer* commands = nullptr;
    const entities::EntityHandle entity = CreateBase(scene, desc, commands);
    if (entities::IsValid(entity))
    {
        commands->Add(entity, light);
    }
    return entity;
}

entities::EntityHandle CreateCamera(Scene& scene, const ObjectDesc& desc, const Camera& camera)
{
    entities::CommandBuffer* commands = nullptr;
    const entities::EntityHandle entity = CreateBase(scene, desc, commands);
    if (entities::IsValid(entity))
    {
        commands->Add(entity, camera);
    }
    return entity;
}

entities::EntityHandle CreateProbe(Scene& scene, const ObjectDesc& desc, const Probe& probe)
{
    entities::CommandBuffer* commands = nullptr;
    const entities::EntityHandle entity = CreateBase(scene, desc, commands);
    if (entities::IsValid(entity))
    {
        commands->Add(entity, probe);
    }
    return entity;
}

SceneResult SetParent(Scene& scene, entities::EntityHandle child, entities::EntityHandle parent)
{
    PROFILE_ZONE("scene::SetParent");
    ApplyPending(scene);  // the walks below read Parent and Depth, which must include every earlier change
    Parent* link = Find<Parent>(scene, child);
    if (link == nullptr || (entities::IsValid(parent) && Find<Parent>(scene, parent) == nullptr))
    {
        return SceneResult::STALE_HANDLE;
    }
    if (child == parent)
    {
        return SceneResult::SELF_PARENT;
    }
    // Cycle test and new depth in one walk up from the new parent: reaching the child means the parent is inside the
    // child's subtree. The walk is bounded by MAX_HIERARCHY_DEPTH because no stored tree is deeper.
    u32 newDepth = 0;
    for (entities::EntityHandle up = parent; entities::IsValid(up); up = Find<Parent>(scene, up)->m_Entity)
    {
        if (up == child)
        {
            return SceneResult::CYCLE;
        }
        ++newDepth;
    }
    if (newDepth >= MAX_HIERARCHY_DEPTH)
    {
        return SceneResult::TOO_DEEP;
    }

    // The subtree with depths relative to the child (breadth-first over the child index).
    const HierarchyIndex index = BuildHierarchyIndex(scene);
    struct Visit
    {
        u32 m_Index;
        u32 m_Relative;
    };
    std::vector<Visit> subtree{ { child.m_Index, 0 } };
    u32 deepest = 0;
    for (u32 cursor = 0; cursor < subtree.size(); ++cursor)
    {
        const Visit visit = subtree[cursor];
        deepest = std::max(deepest, visit.m_Relative);
        for (u32 c = index.m_ChildStart[visit.m_Index]; c < index.m_ChildStart[visit.m_Index + 1]; ++c)
        {
            subtree.push_back({ index.m_Children[c], visit.m_Relative + 1 });
        }
    }
    if (newDepth + deepest >= MAX_HIERARCHY_DEPTH)
    {
        return SceneResult::TOO_DEEP;
    }

    link->m_Entity = parent;
    entities::CommandBuffer& commands = entities::SetupCommands(scene.m_World);
    for (const Visit& visit : subtree)
    {
        const entities::EntityHandle entity = index.m_Handle[visit.m_Index];
        Depth* depth = Find<Depth>(scene, entity);
        const u32 target = newDepth + visit.m_Relative;
        if (depth->m_Value != target)
        {
            RemoveLevelTag(commands, entity, depth->m_Value);
            AddLevelTag(commands, entity, target);
            depth->m_Value = target;
        }
    }
    Find<TransformState>(scene, child)->m_LocalDirty =
        1;  // new parent matrix: recompose; children follow via m_Changed
    MarkLevelDirty(scene, newDepth);
    return SceneResult::OK;
}

void Destroy(Scene& scene, entities::EntityHandle entity)
{
    if (scene.m_World.m_Core.m_Entities.IsAlive(entity))
    {
        entities::GetResource<DestroyQueue>(scene.m_World).m_Entities.push_back(entity);
    }
}

bool IsAlive(Scene& scene, entities::EntityHandle entity)
{
    ApplyPending(scene);
    return Find<Parent>(scene, entity) != nullptr;
}

u32 ObjectCount(Scene& scene)
{
    ApplyPending(scene);
    return ObjectQuery(scene).Count();
}

// ------------------------------------------------------------------------------------------------ transforms
SceneResult SetLocalTransform(Scene& scene, entities::EntityHandle entity, const Transform& local)
{
    if (IsPending(scene, entity))
    {
        ApplyPending(scene);
    }
    Transform* transform = Find<Transform>(scene, entity);
    if (transform == nullptr)
    {
        return SceneResult::STALE_HANDLE;
    }
    *transform = local;
    Find<TransformState>(scene, entity)->m_LocalDirty = 1;
    MarkLevelDirty(scene, Find<Depth>(scene, entity)->m_Value);
    return SceneResult::OK;
}

const Transform* GetLocalTransform(Scene& scene, entities::EntityHandle entity)
{
    ApplyPending(scene);
    return Find<Transform>(scene, entity);
}

const render::Affine* GetWorldTransform(Scene& scene, entities::EntityHandle entity)
{
    ApplyPending(scene);
    const WorldTransform* world = Find<WorldTransform>(scene, entity);
    return world != nullptr ? &world->m_Matrix : nullptr;
}

entities::EntityHandle GetParent(Scene& scene, entities::EntityHandle entity)
{
    ApplyPending(scene);
    const Parent* parent = Find<Parent>(scene, entity);
    return parent != nullptr ? parent->m_Entity : entities::INVALID_ENTITY;
}

u32 GetDepth(Scene& scene, entities::EntityHandle entity)
{
    ApplyPending(scene);
    const Depth* depth = Find<Depth>(scene, entity);
    return depth != nullptr ? depth->m_Value : 0;
}

// ------------------------------------------------------------------------------------------------ selection
void SetSelected(Scene& scene, entities::EntityHandle entity, bool selected)
{
    if (!scene.m_World.m_Core.m_Entities.IsAlive(entity))
    {
        return;
    }
    entities::CommandBuffer& commands = entities::SetupCommands(scene.m_World);
    if (selected)
    {
        commands.Add(entity, Selected{});
    }
    else
    {
        commands.Remove<Selected>(entity);
    }
}

void ClearSelection(Scene& scene)
{
    std::vector<entities::EntityHandle> selection;
    CollectSelection(scene, selection);
    for (const entities::EntityHandle entity : selection)
    {
        SetSelected(scene, entity, false);
    }
}

bool IsSelected(Scene& scene, entities::EntityHandle entity)
{
    ApplyPending(scene);
    return HasTag<Selected>(scene, entity);
}

bool IsHovered(Scene& scene, entities::EntityHandle entity)
{
    ApplyPending(scene);
    return HasTag<Hovered>(scene, entity);
}

void CollectSelection(Scene& scene, std::vector<entities::EntityHandle>& out)
{
    ApplyPending(scene);
    out.clear();
    entities::ComponentBitset required;
    required.set(entities::ComponentIndex<Selected>());
    entities::ArchetypeCore& core = scene.m_World.m_Core;
    const entities::Query<entities::Def<entities::Has<Selected>>> query(&core, core.RegisterQuery(required, {}, "scene selection"));
    query.ForEach
    (
        [&](auto entity)
        {
            out.push_back(entity.Handle());
        }
    );
    std::sort
    (
        out.begin(),
        out.end(),
        [](entities::EntityHandle a, entities::EntityHandle b)
        {
            return a.m_Index < b.m_Index;
        }
    );
}

bool ApplyPickResult(Scene& scene, const PickResult& pick)
{
    ApplyPending(scene);
    const entities::EntityHandle target =
        Find<Parent>(scene, pick.m_Entity) != nullptr ? pick.m_Entity : entities::INVALID_ENTITY;
    const bool previousAlive = Find<Parent>(scene, scene.m_Hovered) != nullptr;
    if (target == scene.m_Hovered && previousAlive)
    {
        return false;  // same entity as before
    }
    if (!entities::IsValid(target) && !previousAlive)
    {
        scene.m_Hovered = entities::INVALID_ENTITY;  // nothing hovered before or after (the old one may have been destroyed)
        return false;
    }
    entities::CommandBuffer& commands = entities::SetupCommands(scene.m_World);
    if (previousAlive)
    {
        commands.Remove<Hovered>(scene.m_Hovered);
    }
    if (entities::IsValid(target))
    {
        commands.Add(target, Hovered{});
    }
    scene.m_Hovered = target;
    return true;
}

// ------------------------------------------------------------------------------------------------ renderer
void AttachRenderTables(Scene& scene, render::InstanceTable* instances, const render::MeshTable* meshes)
{
    RenderExtract& extract = entities::GetResource<RenderExtract>(scene.m_World);
    extract.m_Instances = instances;
    extract.m_Meshes = meshes;
}

SceneResult SetRenderable(
    Scene& scene,
    entities::EntityHandle entity,
    render::MeshHandle mesh,
    render::MaterialHandle material,
    u32 passMask
)
{
    ApplyPending(scene);
    MeshRef* meshRef = Find<MeshRef>(scene, entity);
    if (meshRef == nullptr)
    {
        return SceneResult::STALE_HANDLE;
    }
    *meshRef = { mesh, passMask };
    Find<MaterialRef>(scene, entity)->m_Material = material;
    Find<RenderRow>(scene, entity)->m_Dirty = 1;
    return SceneResult::OK;
}

const ExtractStats& GetExtractStats(Scene& scene)
{
    return entities::GetResource<RenderExtract>(scene.m_World).m_Stats;
}

u32 GetRenderRow(Scene& scene, entities::EntityHandle entity)
{
    ApplyPending(scene);
    const RenderRow* row = Find<RenderRow>(scene, entity);
    return row != nullptr ? row->m_Row : render::INVALID_ROW;
}

// ------------------------------------------------------------------------------------------------ frame
void Update(Scene& scene, f32 deltaSeconds)
{
    PROFILE_ZONE("scene::Update");
    ApplyPending(scene);
    SceneTime& time = entities::GetResource<SceneTime>(scene.m_World);
    time.m_DeltaSeconds = deltaSeconds;
    time.m_ElapsedSeconds += deltaSeconds;
    ++time.m_Frame;
    entities::RunFrame(scene.m_World);
}

u64 WorldChecksum(Scene& scene)
{
    ApplyPending(scene);
    struct Row
    {
        u32 m_Index;
        render::Affine m_Matrix;
    };
    std::vector<Row> rows;
    entities::ComponentBitset required;
    required.set(entities::ComponentIndex<WorldTransform>());
    entities::ArchetypeCore& core = scene.m_World.m_Core;
    const entities::Query<entities::Def<entities::Read<WorldTransform>>> query(&core, core.RegisterQuery(required, {}, "scene world"));
    query.ForEach
    (
        [&](auto entity)
        {
            rows.push_back({ entity.Handle().m_Index, entity.template Get<WorldTransform>().m_Matrix });
        }
    );
    std::sort
    (
        rows.begin(),
        rows.end(),
        [](const Row& a, const Row& b)
        {
            return a.m_Index < b.m_Index;
        }
    );
    u64 hash = core::FNV1A_64_OFFSET;
    for (const Row& row : rows)
    {
        hash = core::Fnv1a64(&row.m_Index, sizeof(row.m_Index), hash);
        hash = core::Fnv1a64(row.m_Matrix.m_V, sizeof(row.m_Matrix.m_V), hash);
    }
    return hash;
}
}  // namespace scene
