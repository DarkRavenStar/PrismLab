// source/scene/systems.h
// The scene's systems and world resources: destroy cascade, transform propagation per depth level, extraction.
#pragma once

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

// ------------------------------------------------------------------------------------------------ level tags at run time
// DepthLevel<L> is a type; these tables turn a run-time depth into the matching Add / Remove command.
void AddLevelTag(entities::CommandBuffer& commands, entities::EntityHandle entity, u32 depth);
void RemoveLevelTag(entities::CommandBuffer& commands, entities::EntityHandle entity, u32 depth);

// Stages, systems and resources of a fresh scene world.
void RegisterSceneSystems(entities::World& world);
}  // namespace scene
