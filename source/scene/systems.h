// source/scene/systems.h
// The scene's systems and world resources: destroy cascade, transform propagation per depth level, extraction.
#pragma once

#include <array>
#include <atomic>
#include <vector>

#include "components.h"
#include "scene.h"

namespace scene
{
// ------------------------------------------------------------------------------------------------ stages
// Structure (sync point): the destroy cascade records its commands; the sync point applies them, so no later stage
//   sees a destroyed entity or a dangling Parent.
// Propagate (barrier): Compose L0, then for L = 1..MAX-1: Gather L, Compose L (edges from declared access only).
// Extract (barrier): writes render::InstanceTable rows.
inline constexpr const char* STAGE_STRUCTURE = "Structure";
inline constexpr const char* STAGE_PROPAGATE = "Propagate";
inline constexpr const char* STAGE_EXTRACT = "Extract";

inline constexpr const char* SYSTEM_DESTROY_CASCADE = "scene::DestroyCascadeSystem";
inline constexpr const char* SYSTEM_EXTRACT = "scene::ExtractRenderInstancesSystem";
// Propagation systems are named "scene::Compose L<n>" and "scene::Gather L<n>".
inline constexpr const char* SYSTEM_COMPOSE_PREFIX = "scene::Compose L";
inline constexpr const char* SYSTEM_GATHER_PREFIX = "scene::Gather L";

// ------------------------------------------------------------------------------------------------ resources
// Entities Destroy() was called on since the last frame (roots of the subtrees to remove).
struct DestroyQueue
{
    std::vector<entities::EntityHandle> m_Entities;
};

// The renderer's tables the extraction writes, plus the rows the destroy cascade freed this frame.
struct RenderExtract
{
    render::InstanceTable* m_Instances = nullptr;
    const render::MeshTable* m_Meshes = nullptr;
    std::vector<u32> m_RemovedRows;  // in entity-index order of the destroyed entities
    ExtractStats m_Stats;
};

// How GatherParentSystem finds the parent's row (the variants exist so the benchmark can measure each fix alone).
enum class ParentLookupMode : u32
{
    QUERY_GET,  // entities::Query::Get per object: liveness, archetype bit, one column search per declared component
    CACHED_COLUMNS,  // handle -> (archetype, row) record, then the columns of the last archetype seen on this thread
};

// Per-level "something changed" bookkeeping so idle levels cost one flag test per row instead of a parent lookup and
// two flag reads. A level has work in a frame when at least one of these holds:
//   m_LocalDirty[L]   an object of level L got a new local transform / parent / was created since the last frame
//                     (set by the Scene facade between frames in m_PendingDirty, snapshotted by the first system),
//   m_Changed[L-1]    a parent's world matrix changed earlier in this frame (the level below composed something),
//   m_Stale[L]        level L changed last frame, so its m_WorldChanged / ParentWorld::m_Changed flags still read 1 and
//                     must be cleared by one more pass (children and extraction read them).
// m_Changed is written by the compose systems of the same frame through a const resource (an atomic flag, stored only
// when not yet set, so there is no write traffic once it is 1); the order Compose L-1 -> Gather L -> Compose L already
// comes from the component access edges.
struct PropagationLevels
{
    entities::ArchetypeCore* m_Core = nullptr;  // for the cached parent lookup
    ParentLookupMode m_LookupMode = ParentLookupMode::CACHED_COLUMNS;
    bool m_ChangedOnly = true;  // false: every level runs every frame (the original behaviour, for the benchmark)
    std::array<u32, MAX_HIERARCHY_DEPTH> m_PendingDirty{};  // written by the facade between frames
    std::array<u32, MAX_HIERARCHY_DEPTH> m_LocalDirty{};  // this frame's snapshot of m_PendingDirty
    std::array<u32, MAX_HIERARCHY_DEPTH> m_Stale{};
    mutable std::array<std::atomic<u32>, MAX_HIERARCHY_DEPTH> m_Changed{};

    bool LevelHasWork(u32 level) const
    {
        if (!m_ChangedOnly)
        {
            return true;
        }
        return m_LocalDirty[level] != 0 || m_Stale[level] != 0 ||
               (level > 0 && m_Changed[level - 1].load(std::memory_order_relaxed) != 0);
    }

    void MarkChanged(u32 level) const
    {
        if (m_Changed[level].load(std::memory_order_relaxed) == 0)
        {
            m_Changed[level].store(1, std::memory_order_relaxed);
        }
    }
};

inline constexpr const char* SYSTEM_BEGIN_PROPAGATION = "scene::BeginPropagationSystem";

// ------------------------------------------------------------------------------------------------ level tags at run time
// DepthLevel<L> is a type; these tables turn a run-time depth into the matching Add / Remove command.
void AddLevelTag(entities::CommandBuffer& commands, entities::EntityHandle entity, u32 depth);
void RemoveLevelTag(entities::CommandBuffer& commands, entities::EntityHandle entity, u32 depth);

// Stages, systems and resources of a fresh scene world.
void RegisterSceneSystems(entities::World& world);
}  // namespace scene
