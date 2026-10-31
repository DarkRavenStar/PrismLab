// source/render/stress.h
// The stress scene: N instances of the five procedural shapes on a jittered lattice, with material variants. One generator
// feeds both the DOD tables and the entity store world, so the two implementations draw the same scene.
#pragma once

#include <vector>

#include <core/types.h>

#include "cull.h"
#include "scene.h"
#include "vecmath.h"

namespace render
{
struct StressDesc
{
    u32 m_Count = 10000;
    u32 m_MaterialVariants = 32;
    u32 m_Seed = 1;
    f32 m_Spacing = 2.0f;  // lattice spacing in world units
};

struct StressInstance
{
    u32 m_Shape = 0;  // MeshShape
    u32 m_Material = 0;  // index into StressScene::m_Materials
    Affine m_WorldFromLocal;
};

// Deterministic (xorshift on m_Seed): same desc, same instances, on every platform.
std::vector<StressInstance> GenerateStressInstances(const StressDesc& desc);

struct StressScene
{
    MeshTable m_Meshes;
    MaterialTable m_Materials;
    InstanceTable m_Instances;
    MeshHandle m_Shapes[MESH_SHAPE_COUNT];
    std::vector<MaterialHandle> m_MaterialHandles;
    std::vector<StressInstance> m_Source;  // what the scene was built from (the entity store fill reads the same list)
    Mat4 m_ViewProj;
    Vec3 m_CameraPosition;
    f32 m_FarDistance = 400.0f;
};

// Meshes + materials only (shared by both fills).
void CreateStressAssets(StressScene& scene, u32 materialVariants);
void CreateStressScene(StressScene& scene, const StressDesc& desc, f32 aspect);
void DestroyStressScene(StressScene& scene);

// Moves `percent` of the instances a little (deterministic from `frame`), marking their rows dirty. Returns rows moved.
u32 AnimateStressScene(StressScene& scene, u32 frame, f32 percent);

struct StressCameraState
{
    Mat4 m_ViewProj;
    Vec3 m_Position;
    f32 m_FarDistance = 0.0f;
};

// Camera for a lattice of `count` instances: just outside the middle of one face of the volume, looking at its centre, orbited around
// the vertical axis by `orbitRadians`. A narrow field of view keeps the visible share well below the whole scene, so the
// cull has real work to reject.
StressCameraState MakeStressCamera(u32 count, f32 spacing, f32 aspect, f32 orbitRadians);
}  // namespace render
