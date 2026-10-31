// source/scene/components.h
// The scene's entity store components (plain structs registered with ENTITIES_COMPONENT) and the hierarchy depth limit.
#pragma once

#include <entities/entities.h>
#include <render/scene.h>

#include "transform.h"

namespace scene
{
// ------------------------------------------------------------------------------------------------ named values
// Deepest hierarchy level + 1. Each level has its own tag type (DepthLevel<L>) and its own pair of propagation systems,
// so the schedule holds 2 * MAX_HIERARCHY_DEPTH - 1 propagation nodes; empty levels cost one bitset walk each.
// 32 covers editor scenes and rigs seen so far; SetParent / Create refuse deeper trees (SceneResult::TOO_DEEP).
constexpr u32 MAX_HIERARCHY_DEPTH = 32;

// ------------------------------------------------------------------------------------------------ transforms
// Every scene object has all of: Transform, WorldTransform, Parent, Depth, ParentWorld, TransformState, NameHash and one
// DepthLevel<L> tag. Keeping the set uniform means reparenting only swaps the level tag (one archetype move) and never
// adds or removes data columns.

// The object-to-world matrix, written by the propagation systems (render::Affine: the instance table's layout).
struct WorldTransform
{
    render::Affine m_Matrix;
};

// The parent entity, entities::INVALID_ENTITY for a root. Changed only through scene::SetParent (never by systems).
struct Parent
{
    entities::EntityHandle m_Entity = entities::INVALID_ENTITY;
};

// Hierarchy depth: 0 for roots. Mirrors the DepthLevel<L> tag (the tag is what queries filter on; this value is what
// code reads without a template).
struct Depth
{
    u32 m_Value = 0;
};

// The parent's world matrix as of this frame, copied by the gather system of the entity's level. A separate component
// (instead of reading the parent inside the compose system) keeps each system's declared access free of a read and a
// write of the same component, so the scheduler can prove the level order (see README, "Propagation").
struct ParentWorld
{
    render::Affine m_Matrix;
    u32 m_Changed = 0;  // 1 when the parent's world matrix changed this frame
};

// Dirty flags as values, not tags: a tag change is an archetype move, far too expensive for "moved this frame".
struct TransformState
{
    u32 m_LocalDirty = 1;  // set by SetLocalTransform / SetParent / creation; cleared by the compose system
    u32 m_WorldChanged = 0;  // written by the compose system every frame: 1 when WorldTransform changed this frame
};

// FNV-1a 64 of the object's name (the name text itself lives in the editor's string pool).
struct NameHash
{
    u64 m_Value = 0;
};

// Level tag: no column, only a signature bit. DepthLevel<L> matches exactly the entities at depth L.
template <u32 L>
struct DepthLevel
{
};

// ------------------------------------------------------------------------------------------------ renderables
// Scene-side references to the renderer's DOD tables. The handles are the renderer's own (render::MeshHandle and
// render::MaterialHandle, generational core::Handle values), so no id mapping is needed.
struct MeshRef
{
    render::MeshHandle m_Mesh;
    u32 m_PassMask = render::PassBit(render::PassKind::FORWARD);
};

struct MaterialRef
{
    render::MaterialHandle m_Material;
};

// The row this entity owns in render::InstanceTable (written by the extraction system only).
struct RenderRow
{
    u32 m_Row = render::INVALID_ROW;
    u32 m_Dirty = 1;  // mesh, material or pass mask changed: the row is re-created at the next extraction
};

// ------------------------------------------------------------------------------------------------ lights, cameras, probes
enum class LightKind : u8
{
    DIRECTIONAL,
    POINT,
    SPOT,
};

// Points along the object's -Z axis (directional and spot).
struct Light
{
    LightKind m_Kind = LightKind::POINT;
    render::Vec3 m_Color = { 1.0f, 1.0f, 1.0f };
    f32 m_Intensity = 1.0f;
    f32 m_Range = 10.0f;  // point and spot
    f32 m_InnerConeRadians = 0.3f;  // spot
    f32 m_OuterConeRadians = 0.5f;  // spot
};

// Looks down the object's -Z axis (render::LookAt convention).
struct Camera
{
    f32 m_FovYRadians = 0.9f;
    f32 m_Near = 0.1f;
    f32 m_Far = 1000.0f;
    u32 m_Orthographic = 0;
    f32 m_OrthoHeight = 10.0f;
};

enum class ProbeKind : u8
{
    REFLECTION,
    IRRADIANCE,
};

struct Probe
{
    ProbeKind m_Kind = ProbeKind::REFLECTION;
    f32 m_Radius = 5.0f;
    u32 m_Resolution = 128;
};

// ------------------------------------------------------------------------------------------------ editor state tags
struct Selected
{
};

struct Hovered
{
};

ENTITIES_COMPONENT(Transform)
ENTITIES_COMPONENT(WorldTransform)
ENTITIES_COMPONENT(Parent)
ENTITIES_COMPONENT(Depth)
ENTITIES_COMPONENT(ParentWorld)
ENTITIES_COMPONENT(TransformState)
ENTITIES_COMPONENT(NameHash)
ENTITIES_COMPONENT(MeshRef)
ENTITIES_COMPONENT(MaterialRef)
ENTITIES_COMPONENT(RenderRow)
ENTITIES_COMPONENT(Light)
ENTITIES_COMPONENT(Camera)
ENTITIES_COMPONENT(Probe)
ENTITIES_COMPONENT(Selected)
ENTITIES_COMPONENT(Hovered)
}  // namespace scene
