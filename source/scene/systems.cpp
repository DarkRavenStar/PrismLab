// source/scene/systems.cpp
// Destroy cascade, level-by-level transform propagation and extraction into render::InstanceTable.
#include "systems.h"

#include <algorithm>
#include <array>
#include <string>
#include <utility>

#include <profile/profile.h>

namespace scene
{
namespace
{
constexpr u32 NO_NODE = ~0u;

// ------------------------------------------------------------------------------------------------ level tag tables
using LevelTagFn = void (*)(entities::CommandBuffer&, entities::EntityHandle);

template <u32 L>
void AddLevelTagOf(entities::CommandBuffer& commands, entities::EntityHandle entity)
{
    commands.Add(entity, DepthLevel<L>{});
}

template <u32 L>
void RemoveLevelTagOf(entities::CommandBuffer& commands, entities::EntityHandle entity)
{
    commands.Remove<DepthLevel<L>>(entity);
}

template <u32... Ls>
constexpr std::array<LevelTagFn, MAX_HIERARCHY_DEPTH> MakeAddTable(std::integer_sequence<u32, Ls...>)
{
    return { &AddLevelTagOf<Ls>... };
}

template <u32... Ls>
constexpr std::array<LevelTagFn, MAX_HIERARCHY_DEPTH> MakeRemoveTable(std::integer_sequence<u32, Ls...>)
{
    return { &RemoveLevelTagOf<Ls>... };
}

constexpr std::array<LevelTagFn, MAX_HIERARCHY_DEPTH> ADD_LEVEL_TAG =
    MakeAddTable(std::make_integer_sequence<u32, MAX_HIERARCHY_DEPTH>{});
constexpr std::array<LevelTagFn, MAX_HIERARCHY_DEPTH> REMOVE_LEVEL_TAG =
    MakeRemoveTable(std::make_integer_sequence<u32, MAX_HIERARCHY_DEPTH>{});

// ------------------------------------------------------------------------------------------------ destroy cascade
// Runs once per frame in the Structure stage. For every queued root it finds the whole subtree and records one destroy
// per entity; the stage's sync point applies them before propagation, so no later system sees a dangling Parent.
// Children are found from Parent alone (no child lists to keep consistent): one pass builds a parent -> children index
// (counting sort by parent index), then a breadth-first walk from the queued roots. O(objects) on frames that destroy
// something, nothing otherwise. Destroys are recorded in entity-index order, so the flush and the freed render rows do
// not depend on the queue order or the thread count.
void DestroyCascadeSystem(
    entities::Query<entities::Def<entities::Read<Parent>, entities::OptRead<RenderRow>>> objects,
    DestroyQueue& queue,
    RenderExtract& extract,
    entities::Commands commands
)
{
    if (queue.m_Entities.empty())
    {
        return;
    }
    PROFILE_ZONE("scene::DestroyCascadeSystem");
    struct Node
    {
        entities::EntityHandle m_Handle;
        u32 m_ParentIndex = NO_NODE;
        u32 m_Row = render::INVALID_ROW;
    };
    std::vector<Node> nodes;
    u32 indexLimit = 0;
    objects.ForEach
    (
        [&](auto entity)
        {
            const RenderRow* row = entity.template TryGet<RenderRow>();
            const entities::EntityHandle parent = entity.template Get<Parent>().m_Entity;
            nodes.push_back({ entity.Handle(),
                              entities::IsValid(parent) ? parent.m_Index : NO_NODE,
                              row ? row->m_Row : render::INVALID_ROW });
            indexLimit = std::max(indexLimit, entity.Handle().m_Index + 1);
        }
    );

    // nodeOf[entity index] -> position in nodes; childStart / children: CSR adjacency by parent entity index.
    std::vector<u32> nodeOf(indexLimit, NO_NODE);
    std::vector<u32> childStart(indexLimit + 1, 0);
    for (u32 i = 0; i < nodes.size(); ++i)
    {
        nodeOf[nodes[i].m_Handle.m_Index] = i;
        if (nodes[i].m_ParentIndex != NO_NODE && nodes[i].m_ParentIndex < indexLimit)
        {
            ++childStart[nodes[i].m_ParentIndex + 1];
        }
    }
    for (u32 i = 0; i < indexLimit; ++i)
    {
        childStart[i + 1] += childStart[i];
    }
    std::vector<u32> children(childStart[indexLimit]);
    std::vector<u32> fill(childStart.begin(), childStart.end() - 1);
    for (u32 i = 0; i < nodes.size(); ++i)
    {
        if (nodes[i].m_ParentIndex != NO_NODE && nodes[i].m_ParentIndex < indexLimit)
        {
            children[fill[nodes[i].m_ParentIndex]++] = i;
        }
    }

    std::vector<u8> doomed(nodes.size(), 0);
    std::vector<u32> walk;
    for (const entities::EntityHandle root : queue.m_Entities)
    {
        if (root.m_Index >= indexLimit || nodeOf[root.m_Index] == NO_NODE)
        {
            continue;  // already dead (destroyed twice, or by an earlier frame) or not a scene object
        }
        const u32 node = nodeOf[root.m_Index];
        if (nodes[node].m_Handle != root || doomed[node] != 0)
        {
            continue;  // stale handle (slot reused) or already inside another doomed subtree
        }
        doomed[node] = 1;
        walk.push_back(node);
    }
    for (u32 cursor = 0; cursor < walk.size(); ++cursor)
    {
        const u32 entityIndex = nodes[walk[cursor]].m_Handle.m_Index;
        for (u32 c = childStart[entityIndex]; c < childStart[entityIndex + 1]; ++c)
        {
            if (doomed[children[c]] == 0)
            {
                doomed[children[c]] = 1;
                walk.push_back(children[c]);
            }
        }
    }
    std::sort
    (
        walk.begin(),
        walk.end(),
        [&](u32 a, u32 b)
        {
            return nodes[a].m_Handle.m_Index < nodes[b].m_Handle.m_Index;
        }
    );
    for (const u32 node : walk)
    {
        commands.Destroy(nodes[node].m_Handle);
        if (nodes[node].m_Row != render::INVALID_ROW)
        {
            extract.m_RemovedRows.push_back(nodes[node].m_Row);
        }
    }
    queue.m_Entities.clear();
}

// ------------------------------------------------------------------------------------------------ propagation
// Level L is processed by two per-entity systems, both filtered to DepthLevel<L> by a tag (free, no per-row test):
//   Gather L : reads the parent's WorldTransform + TransformState (random access, read only), writes ParentWorld
//   Compose L: reads Transform + ParentWorld, writes WorldTransform + TransformState
// Registration order is Compose 0, Gather 1, Compose 1, Gather 2, ... and the scheduler adds an edge wherever two
// systems' declared access conflicts:
//   Compose L-1 -> Gather L   [W->R WorldTransform, TransformState]   parents are final before children copy them
//   Gather L    -> Compose L  [W->R ParentWorld]                     the copy is complete before children compose
// So the stage is a chain of levels, each level parallel over its chunks, with no locks and no hand-written order: the
// same result as running every system serially in registration order, for any thread count. Inside one system no row is
// both read and written by different chunks: Entity<> writes only its own row, and the Query<> used for the parent is
// read only (a writing Query<> would force serial chunks). Dirty skipping: an entity whose local transform did not change
// and whose parent did not move keeps its WorldTransform and reports m_WorldChanged = 0, which its children read.
using ParentQuery = entities::Query<entities::Def<entities::Read<WorldTransform>, entities::Read<TransformState>>>;

void ComposeRootSystem(
    entities::Entity<
        entities::Def<entities::Read<Transform>, entities::Write<TransformState>, entities::Write<WorldTransform>, entities::Has<DepthLevel<0>>>>
        entity,
    const PropagationLevels& levels
)
{
    if (!levels.LevelHasWork(0))
    {
        return;
    }
    TransformState& state = entity.Get<TransformState>();
    if (state.m_LocalDirty == 0)
    {
        state.m_WorldChanged = 0;
        return;
    }
    entity.Get<WorldTransform>().m_Matrix = LocalMatrix(entity.Get<Transform>());
    state.m_LocalDirty = 0;
    state.m_WorldChanged = 1;
    levels.MarkChanged(0);
}

// Rolls the per-level bookkeeping once per frame, before the first compose (see PropagationLevels).
void BeginPropagationSystem(PropagationLevels& levels)
{
    for (u32 level = 0; level < MAX_HIERARCHY_DEPTH; ++level)
    {
        levels.m_Stale[level] = levels.m_Changed[level].load(std::memory_order_relaxed);
        levels.m_Changed[level].store(0, std::memory_order_relaxed);
        levels.m_LocalDirty[level] = levels.m_PendingDirty[level];
        levels.m_PendingDirty[level] = 0;
    }
}

// The parent's two columns, resolved once per archetype and thread (not per object). The cache key (archetype, block
// address, capacity) fixes the column offsets, so a flush that reallocates a block invalidates it by itself.
struct ParentColumns
{
    const entities::Archetype* m_Archetype = nullptr;
    const u8* m_Block = nullptr;
    u32 m_Capacity = 0;
    const WorldTransform* m_World = nullptr;
    const TransformState* m_State = nullptr;
};

// Parent's (world, state) pointers for a handle; false when dead or not a scene object. Same checks as Query::Get
// (liveness, both columns present), different cost: no per-object column search.
bool FindParentCached(
    const entities::ArchetypeCore& core,
    entities::EntityHandle handle,
    const WorldTransform*& world,
    const TransformState*& state
)
{
    thread_local ParentColumns cache;
    if (!core.m_Entities.IsAlive(handle))
    {
        return false;
    }
    const entities::EntityRecord& record = core.m_Entities[handle.m_Index];
    const entities::Archetype* archetype = core.m_Archetypes.Get(record.m_Archetype);
    if (archetype == nullptr)
    {
        return false;
    }
    if (cache.m_Archetype != archetype || cache.m_Block != archetype->m_Block ||
        cache.m_Capacity != archetype->m_Capacity)
    {
        cache.m_Archetype = archetype;
        cache.m_Block = archetype->m_Block;
        cache.m_Capacity = archetype->m_Capacity;
        cache.m_World =
            static_cast<const WorldTransform*>(entities::ArchetypeColumnFor(*archetype, entities::ComponentId<WorldTransform>()));
        cache.m_State =
            static_cast<const TransformState*>(entities::ArchetypeColumnFor(*archetype, entities::ComponentId<TransformState>()));
    }
    if (cache.m_World == nullptr || cache.m_State == nullptr)
    {
        return false;
    }
    world = cache.m_World + record.m_Row;
    state = cache.m_State + record.m_Row;
    return true;
}

template <u32 L>
void GatherParentSystem(
    entities::Entity<
        entities::Def<entities::Read<Parent>, entities::Read<TransformState>, entities::Write<ParentWorld>, entities::Has<DepthLevel<L>>>>
        entity,
    ParentQuery parents,
    const PropagationLevels& levels
)
{
    if (!levels.LevelHasWork(L))
    {
        return;
    }
    ParentWorld& out = entity.template Get<ParentWorld>();
    const WorldTransform* parentWorld = nullptr;
    const TransformState* parentState = nullptr;
    if (levels.m_LookupMode == ParentLookupMode::CACHED_COLUMNS)
    {
        if (!FindParentCached(*levels.m_Core, entity.template Get<Parent>().m_Entity, parentWorld, parentState))
        {
            out.m_Changed =
                0;  // unreachable while the cascade holds (a parent outlives its children); keep the old copy
            return;
        }
    }
    else
    {
        const auto parent = parents.Get(entity.template Get<Parent>().m_Entity);
        if (!parent)
        {
            out.m_Changed = 0;
            return;
        }
        parentWorld = &parent->template Get<WorldTransform>();
        parentState = &parent->template Get<TransformState>();
    }
    out.m_Changed = parentState->m_WorldChanged;
    if (out.m_Changed != 0 || entity.template Get<TransformState>().m_LocalDirty != 0)
    {
        out.m_Matrix = parentWorld->m_Matrix;
    }
}

template <u32 L>
void ComposeChildSystem(
    entities::Entity<entities::Def<
        entities::Read<Transform>,
        entities::Read<ParentWorld>,
        entities::Write<TransformState>,
        entities::Write<WorldTransform>,
        entities::Has<DepthLevel<L>>>> entity,
    const PropagationLevels& levels
)
{
    if (!levels.LevelHasWork(L))
    {
        return;
    }
    TransformState& state = entity.template Get<TransformState>();
    const ParentWorld& parent = entity.template Get<ParentWorld>();
    if (state.m_LocalDirty == 0 && parent.m_Changed == 0)
    {
        state.m_WorldChanged = 0;
        return;
    }
    entity.template Get<WorldTransform>().m_Matrix =
        MultiplyAffine(parent.m_Matrix, LocalMatrix(entity.template Get<Transform>()));
    state.m_LocalDirty = 0;
    state.m_WorldChanged = 1;
    levels.MarkChanged(L);
}

template <u32 L>
void RegisterLevel(entities::Schedule& schedule)
{
    if constexpr (L == 0)
    {
        entities::AddSystem<&BeginPropagationSystem>
        (
            schedule,
            { .m_Name = SYSTEM_BEGIN_PROPAGATION, .m_Stage = STAGE_PROPAGATE }
        );
        entities::AddSystem<&ComposeRootSystem>
        (
            schedule,
            { .m_Name = std::string(SYSTEM_COMPOSE_PREFIX) + "0", .m_Stage = STAGE_PROPAGATE }
        );
    }
    else
    {
        entities::AddSystem<&GatherParentSystem<L>>
        (
            schedule,
            { .m_Name = std::string(SYSTEM_GATHER_PREFIX) + std::to_string(L), .m_Stage = STAGE_PROPAGATE }
        );
        entities::AddSystem<&ComposeChildSystem<L>>
        (
            schedule,
            { .m_Name = std::string(SYSTEM_COMPOSE_PREFIX) + std::to_string(L), .m_Stage = STAGE_PROPAGATE }
        );
    }
}

template <u32... Ls>
void RegisterLevels(entities::Schedule& schedule, std::integer_sequence<u32, Ls...>)
{
    (RegisterLevel<Ls>(schedule), ...);  // comma fold: left to right, so levels register in order
}

// ------------------------------------------------------------------------------------------------ extraction
// Writes the renderer's DOD instance table (render/scene.h) from the entity store. The table stays the renderer's: rows are
// stable ids mirrored to the GPU, which an archetype row is not (see README, "What stays DOD").
// Order, so the table is byte-identical to building it by hand (render::AddInstance in entity-index order):
//   1. free the rows of entities the cascade destroyed (entity-index order),
//   2. re-create rows whose mesh / material / pass mask changed (removed now, added in step 4),
//   3. SetTransform for rows whose world matrix changed this frame,
//   4. AddInstance for new rows, sorted by entity index.
// Serial on purpose: it writes a resource (the table) and appends to its free list, which a parallel version would have
// to merge in a fixed order; at 100k changed rows it costs what render::SetTransform costs (README numbers).
void ExtractRenderInstancesSystem(
    entities::Query<entities::Def<
        entities::Read<WorldTransform>,
        entities::Read<TransformState>,
        entities::Read<MeshRef>,
        entities::Read<MaterialRef>,
        entities::Write<RenderRow>>> renderables,
    RenderExtract& extract
)
{
    PROFILE_ZONE("scene::ExtractRenderInstancesSystem");
    extract.m_Stats = {};
    if (extract.m_Instances == nullptr || extract.m_Meshes == nullptr)
    {
        extract.m_RemovedRows.clear();
        return;
    }
    render::InstanceTable& table = *extract.m_Instances;
    const render::MeshTable& meshes = *extract.m_Meshes;
    for (const u32 row : extract.m_RemovedRows)
    {
        render::RemoveInstance(table, row);
        ++extract.m_Stats.m_Removed;
    }
    extract.m_RemovedRows.clear();

    std::vector<entities::EntityHandle> added;
    renderables.ForEach
    (
        [&](auto entity)
        {
            RenderRow& row = entity.template Get<RenderRow>();
            if (row.m_Row != render::INVALID_ROW && row.m_Dirty != 0)
            {
                render::RemoveInstance(table, row.m_Row);
                ++extract.m_Stats.m_Removed;
                row.m_Row = render::INVALID_ROW;
            }
            if (row.m_Row == render::INVALID_ROW)
            {
                added.push_back(entity.Handle());
                return;
            }
            if (entity.template Get<TransformState>().m_WorldChanged != 0)
            {
                render::SetTransform(table, meshes, row.m_Row, entity.template Get<WorldTransform>().m_Matrix);
                ++extract.m_Stats.m_Updated;
            }
        }
    );
    std::sort
    (
        added.begin(),
        added.end(),
        [](entities::EntityHandle a, entities::EntityHandle b)
        {
            return a.m_Index < b.m_Index;
        }
    );
    for (const entities::EntityHandle handle : added)
    {
        const auto entity = renderables.Get(handle);
        RenderRow& row = entity->template Get<RenderRow>();
        const MeshRef& mesh = entity->template Get<MeshRef>();
        row.m_Row = render::AddInstance
        (
            table,
            meshes,
            {
                .m_Mesh = mesh.m_Mesh,
                .m_Material = entity->template Get<MaterialRef>().m_Material,
                .m_WorldFromLocal = entity->template Get<WorldTransform>().m_Matrix,
                .m_PassMask = mesh.m_PassMask,
            }
        );
        row.m_Dirty = 0;  // a stale mesh handle leaves INVALID_ROW and is retried only after SetRenderable
        ++extract.m_Stats.m_Added;
    }
}
}  // namespace

void AddLevelTag(entities::CommandBuffer& commands, entities::EntityHandle entity, u32 depth)
{
    ADD_LEVEL_TAG[depth](commands, entity);
}

void RemoveLevelTag(entities::CommandBuffer& commands, entities::EntityHandle entity, u32 depth)
{
    REMOVE_LEVEL_TAG[depth](commands, entity);
}

void RegisterSceneSystems(entities::World& world)
{
    entities::AddResource<DestroyQueue>(world);
    entities::AddResource<RenderExtract>(world);
    entities::AddResource<SceneTime>(world);
    entities::AddResource<PropagationLevels>(world).m_Core = &world.m_Core;
    entities::Schedule& schedule = entities::GetSchedule(world);
    schedule.SetStages({ { STAGE_STRUCTURE, true }, { STAGE_PROPAGATE, false }, { STAGE_EXTRACT, false } });
    entities::AddSystem<&DestroyCascadeSystem>(schedule, { .m_Name = SYSTEM_DESTROY_CASCADE, .m_Stage = STAGE_STRUCTURE });
    RegisterLevels(schedule, std::make_integer_sequence<u32, MAX_HIERARCHY_DEPTH>{});
    entities::AddSystem<&ExtractRenderInstancesSystem>(schedule, { .m_Name = SYSTEM_EXTRACT, .m_Stage = STAGE_EXTRACT });
}
}  // namespace scene
