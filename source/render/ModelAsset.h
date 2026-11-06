// source/render/ModelAsset.h
// A loaded 3D model as plain data (host-free): triangle primitives, metallic-roughness materials, decoded images and a flat list of
// instances (one per mesh node, with the node's world transform). It is what the glTF importer (GltfImport.h) produces and what the
// renderer registers into its tables (RegisterModel); nothing here knows about glTF or the GPU.
#pragma once

#include <string>
#include <vector>

#include <core/BasicTypes.h>
#include <core/Math.h>
#include <jobs/JobSystem.h>

#include "Lights.h"
#include "Mesh.h"
#include "ModelMaterial.h"

namespace render
{
// A decoded 8-bit RGBA image. Colour data (base colour, emissive) is sRGB-encoded, the rest is linear.
struct ModelImage
{
    u32 m_Width = 0;
    u32 m_Height = 0;
    bool m_IsSrgb = false;
    std::vector<u8> m_Rgba;  // m_Width * m_Height * 4; empty when the file could not be decoded
};

struct ModelPrimitive
{
    MeshGeometry m_Mesh;
    u32 m_Material = NO_INDEX;  // index into ModelAsset::m_Materials; NO_INDEX = the default material
    std::vector<f32> m_SecondUv = {};  // TEXCOORD_1 as (u, v) pairs, one per vertex; empty when the primitive has none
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
    std::vector<ModelSampler> m_Samplers;
    std::vector<ModelInstance> m_Instances;
    std::vector<LightRecord> m_Lights;  // KHR_lights_punctual lights of the file, in model space (position and direction already transformed by the node)
    core::Sphere m_BoundingSphere;  // all instances together, in model space
};

// The mip chain of one image: level 0 is the image itself, each next level halves the size (box filter, rounded; odd edges
// clamp), down to 1 x 1.
struct ImageMipChain
{
    std::vector<std::vector<u8>> m_Levels;  // RGBA8 per level, level 0 first
    std::vector<u32> m_Widths;
    std::vector<u32> m_Heights;
};
ImageMipChain BuildImageMipChain(const ModelImage& image);

// Mip chains for every image of the model that decoded (empty chain otherwise). With `jobs` the images run in parallel on the
// job system the caller owns (one task per image); without it they run one after the other. Same result either way.
std::vector<ImageMipChain> BuildModelMipChains(const ModelAsset& model, jobs::JobSystem* jobs);

// Orders `drawOrder` (indices into `centers`) back to front: farthest from `eye` first, so nearer surfaces blend over farther
// ones. Stable, so equal distances keep their order. Used by the transparent pass of the viewer.
void SortBackToFront(std::vector<u32>& drawOrder, const std::vector<core::Vec3>& centers, core::Vec3 eye);

// Fills m_Bounds from the instances' primitive bounds.
void ComputeModelBounds(ModelAsset& model);

// The classic material test: a grid of spheres, metallic 0 to 1 down the rows, roughness 0.05 to 1 along the columns, one
// base colour. Needs no file, so it is the golden image and the viewer's built-in model.
ModelAsset MakeMaterialGridModel(u32 columns, u32 rows);

// The material grid standing above a ground plane, with a cube on the ground in front of it: something to cast shadows on
// something. No lights of its own (the viewer adds them, prismlab_render --light).
ModelAsset MakeLitGridModel(u32 columns, u32 rows);

// Alpha test scene: a row of coloured spheres seen through three alpha-blended panes (different alpha and tint) plus one
// alpha-masked checker card, all in front of a lit back wall. Exercises the sorted transparent pass and masked shadows.
ModelAsset MakeAlphaBlendModel();

// Clearcoat and texture transform scene: a row of spheres, each with a checker texture and a different KHR_texture_transform
// (identity, scaled, rotated, offset, UV set 1), and a row of clearcoated spheres (clearcoat 0 to 1, rough base).
ModelAsset MakeClearcoatTransformModel();
}  // namespace render
