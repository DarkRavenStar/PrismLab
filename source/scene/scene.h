// source/scene/scene.h
// scene::Scene: the editor scene on engine/entities (hierarchy, transform propagation, selection, extraction to the renderer).
#pragma once

#include <vector>

#include <jobs/jobs.h>

#include "components.h"

namespace scene
{
// ------------------------------------------------------------------------------------------------ results
enum class SceneResult : u8
{
    OK,
    STALE_HANDLE,  // the entity (or the new parent) is dead or is not a scene object
    SELF_PARENT,  // SetParent(a, a)
    CYCLE,  // the new parent is inside the child's own subtree
    TOO_DEEP,  // the result would be MAX_HIERARCHY_DEPTH levels or deeper
};

// ------------------------------------------------------------------------------------------------ descriptors
struct ObjectDesc
{
    entities::EntityHandle m_Parent = entities::INVALID_ENTITY;
    Transform m_Local{};
    u64 m_NameHash = 0;
    // A null mesh (the default) makes an empty object: a group, a light, a camera or a probe. With a mesh, the object
    // gets MeshRef, MaterialRef and RenderRow and is extracted into the attached render::InstanceTable.
    render::MeshHandle m_Mesh;
    render::MaterialHandle m_Material;
    u32 m_PassMask = render::PassBit(render::PassKind::FORWARD);
};

// What the editor's picking (a ray or an ID buffer read-back) found under the cursor; INVALID_ENTITY for nothing.
struct PickResult
{
    entities::EntityHandle m_Entity = entities::INVALID_ENTITY;
    f32 m_Distance = 0.0f;
};

// Frame time, a world resource (systems may read it; none of the built-in ones does yet).
struct SceneTime
{
    f32 m_DeltaSeconds = 0.0f;
    f64 m_ElapsedSeconds = 0.0;
    u64 m_Frame = 0;
};

// What the last extraction did (a world resource, also read by tests and the bench).
struct ExtractStats
{
    u32 m_Added = 0;
    u32 m_Updated = 0;
    u32 m_Removed = 0;
};

// ------------------------------------------------------------------------------------------------ the scene
// One entities::World with the scene's resources and schedule (stages "Structure" -> "Propagate" -> "Extract"; README).
// Public members on purpose (DOD style): tools read m_World directly. Not copyable or movable (the world is not).
struct Scene
{
    explicit Scene(jobs::JobSystem& jobs);
    Scene(const Scene&) = delete;
    Scene& operator=(const Scene&) = delete;

    entities::World m_World;
    u32 m_ObjectQuery = 0;  // registered query: every entity with Parent (= every scene object)
    entities::EntityHandle m_Hovered = entities::INVALID_ENTITY;
};

// ------------------------------------------------------------------------------------------------ objects
// Creation is immediate for the handle and deferred for the data: the entity id is reserved at once (the handle can be
// stored, parented to and selected right away) and its components land at the next flush (any call below that reads
// data, or Update). Returns INVALID_ENTITY when the parent is stale or the hierarchy would get too deep.
entities::EntityHandle CreateObject(Scene& scene, const ObjectDesc& desc);
entities::EntityHandle CreateLight(Scene& scene, const ObjectDesc& desc, const Light& light);
entities::EntityHandle CreateCamera(Scene& scene, const ObjectDesc& desc, const Camera& camera);
entities::EntityHandle CreateProbe(Scene& scene, const ObjectDesc& desc, const Probe& probe);

// Reparents `child` under `parent` (INVALID_ENTITY = make it a root), keeping its local transform. Refuses a cycle, a
// self parent and a tree deeper than MAX_HIERARCHY_DEPTH. Depths of the whole subtree are updated at once; the level
// tags move at the next flush.
SceneResult SetParent(Scene& scene, entities::EntityHandle child, entities::EntityHandle parent);

// Deferred destroy: the entity and its whole subtree go at the "Structure" sync point of the next Update (the cascade
// system records one destroy command per descendant). Until then the handle stays alive.
void Destroy(Scene& scene, entities::EntityHandle entity);

// Alive and a scene object. False for stale handles (after the destroying Update) and handles of other worlds.
bool IsAlive(Scene& scene, entities::EntityHandle entity);
u32 ObjectCount(Scene& scene);

// ------------------------------------------------------------------------------------------------ transforms
// Writes the local transform and marks it dirty; the world matrix follows at the next Update.
SceneResult SetLocalTransform(Scene& scene, entities::EntityHandle entity, const Transform& local);
// nullptr when the entity is stale. Pointers are valid until the next structural change (flush or Update).
const Transform* GetLocalTransform(Scene& scene, entities::EntityHandle entity);
const render::Affine* GetWorldTransform(Scene& scene, entities::EntityHandle entity);
entities::EntityHandle GetParent(Scene& scene, entities::EntityHandle entity);
u32 GetDepth(Scene& scene, entities::EntityHandle entity);

// ------------------------------------------------------------------------------------------------ selection (editor)
// Tags: adding or removing one moves the entity to another archetype at the next flush (rare, user-driven changes).
void SetSelected(Scene& scene, entities::EntityHandle entity, bool selected);
void ClearSelection(Scene& scene);
bool IsSelected(Scene& scene, entities::EntityHandle entity);
bool IsHovered(Scene& scene, entities::EntityHandle entity);
// Selected entities in entity-index order.
void CollectSelection(Scene& scene, std::vector<entities::EntityHandle>& out);
// Moves the Hovered tag to the picked entity (or clears it for an empty pick). Returns true when the hover changed.
bool ApplyPickResult(Scene& scene, const PickResult& pick);

// ------------------------------------------------------------------------------------------------ renderer
// Extraction target: the renderer's own DOD tables (render/scene.h). Null tables switch extraction off. The scene
// never owns them; the extraction system adds, updates and removes rows through render::AddInstance / SetTransform /
// RemoveInstance, so the renderer keeps consuming exactly the table it consumes today.
void AttachRenderTables(Scene& scene, render::InstanceTable* instances, const render::MeshTable* meshes);
// Changes what a mesh object draws; the row is re-created at the next extraction.
SceneResult SetRenderable
(
    Scene& scene,
    entities::EntityHandle entity,
    render::MeshHandle mesh,
    render::MaterialHandle material,
    u32 passMask
);
const ExtractStats& GetExtractStats(Scene& scene);
// The instance-table row of a mesh object, render::INVALID_ROW before its first extraction.
u32 GetRenderRow(Scene& scene, entities::EntityHandle entity);

// ------------------------------------------------------------------------------------------------ frame
// Applies pending creates / reparents / tags, then runs the schedule once: destroy cascade (sync point), transform
// propagation level by level, extraction.
void Update(Scene& scene, f32 deltaSeconds);
// Applies pending structure changes now (Update does it too). Every read helper above calls it first.
void ApplyPending(Scene& scene);

// FNV-1a 64 over every object's (entity index, world matrix bytes) in entity-index order: one number per scene state,
// used by the determinism tests and the bench.
u64 WorldChecksum(Scene& scene);
}  // namespace scene
