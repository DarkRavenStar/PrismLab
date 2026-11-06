// source/render/ModelAsset.h
// A loaded 3D model as plain data (host-free): triangle primitives, metallic-roughness materials, decoded images and a flat list of
// instances (one per mesh node, with the node's world transform). It is what the glTF importer (GltfImport.h) produces and what the
// renderer registers into its tables (RegisterModel); nothing here knows about glTF or the GPU.
#pragma once

#include <string>
#include <vector>

#include <core/BasicTypes.h>
#include <core/Math.h>

#include "Lights.h"
#include "Mesh.h"

namespace render
{
constexpr u32 NO_INDEX = 0xffffffffu;

// A decoded 8-bit RGBA image. Colour data (base colour, emissive) is sRGB-encoded, the rest is linear.
struct ModelImage
{
    u32 m_Width = 0;
    u32 m_Height = 0;
    bool m_IsSrgb = false;
    std::vector<u8> m_Rgba;  // m_Width * m_Height * 4; empty when the file could not be decoded
};

enum class AlphaMode : u8
{
    OPAQUE_SURFACE,
    MASK,
    BLEND,
};

// glTF metallic-roughness material. Every texture field is an index into ModelAsset::m_Images or NO_INDEX.
struct ModelMaterial
{
    std::string m_Name;
    f32 m_BaseColor[4] = { 1.0f, 1.0f, 1.0f, 1.0f };  // linear RGBA factor
    f32 m_Metallic = 1.0f;
    f32 m_Roughness = 1.0f;
    f32 m_Emissive[3] = {};  // linear RGB factor
    f32 m_NormalScale = 1.0f;
    f32 m_OcclusionStrength = 1.0f;
    f32 m_AlphaCutoff = 0.5f;
    AlphaMode m_AlphaMode = AlphaMode::OPAQUE_SURFACE;
    bool m_IsDoubleSided = false;
    u32 m_BaseColorImage = NO_INDEX;
    u32 m_MetallicRoughnessImage = NO_INDEX;  // green = roughness, blue = metallic
    u32 m_NormalImage = NO_INDEX;
    u32 m_OcclusionImage = NO_INDEX;  // red
    u32 m_EmissiveImage = NO_INDEX;
};

struct ModelPrimitive
{
    MeshGeometry m_Mesh;
    u32 m_Material = NO_INDEX;  // index into ModelAsset::m_Materials; NO_INDEX = the default material
};

// One draw of one primitive at a world transform (the node hierarchy is flattened on import).
struct ModelInstance
{
    u32 m_Primitive = 0;
    u32 m_Material = NO_INDEX;  // overrides the primitive's material when set (one mesh, many looks)
    core::Affine m_WorldFromLocal;
};

struct ModelAsset
{
    std::string m_Name;
    std::string m_Copyright;  // the file's own asset.copyright, for the licence list next to test assets
    std::vector<ModelPrimitive> m_Primitives;
    std::vector<ModelMaterial> m_Materials;
    std::vector<ModelImage> m_Images;
    std::vector<ModelInstance> m_Instances;
    std::vector<LightRecord> m_Lights;  // KHR_lights_punctual lights of the file, in model space (position and direction already transformed by the node)
    core::Sphere m_BoundingSphere;  // all instances together, in model space
};

// Fills m_Bounds from the instances' primitive bounds.
void ComputeModelBounds(ModelAsset& model);

// The classic material test: a grid of spheres, metallic 0 to 1 down the rows, roughness 0.05 to 1 along the columns, one
// base colour. Needs no file, so it is the golden image and the viewer's built-in model.
ModelAsset MakeMaterialGridModel(u32 columns, u32 rows);

// The material grid standing above a ground plane, with a cube on the ground in front of it: something to cast shadows on
// something. No lights of its own (the viewer adds them, prismlab_render --light).
ModelAsset MakeLitGridModel(u32 columns, u32 rows);
}  // namespace render
