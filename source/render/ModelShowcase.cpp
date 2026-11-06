// source/render/ModelShowcase.cpp
#include "ModelShowcase.h"

#include <algorithm>
#include <cmath>

namespace render
{
namespace
{
// Model space to a unit-sized, centred model: scale to a bounding sphere of radius 0.5, move the centre to the origin.
core::Affine NormalizingTransform(const ModelAsset& model)
{
    const f32 scale = 0.5f / std::fmax(model.m_BoundingSphere.m_Radius, 1e-4f);
    core::Affine normalizingTransform = core::MakeAffine({}, 0.0f, scale);
    normalizingTransform.m_Values[3] = -model.m_BoundingSphere.m_Center.m_X * scale;
    normalizingTransform.m_Values[7] = -model.m_BoundingSphere.m_Center.m_Y * scale;
    normalizingTransform.m_Values[11] = -model.m_BoundingSphere.m_Center.m_Z * scale;
    return normalizingTransform;
}

// A deterministic tint per variant: variant 0 keeps the model's colours, the others scale the channels by a fixed pattern.
void TintFor(u32 variant, f32 (&tint)[3])
{
    static const f32 PATTERN[8][3] = { { 1.0f, 1.0f, 1.0f },   { 1.0f, 0.55f, 0.45f }, { 0.5f, 0.85f, 0.5f },
                                       { 0.5f, 0.6f, 1.0f },   { 1.0f, 0.9f, 0.4f },   { 0.9f, 0.5f, 0.9f },
                                       { 0.5f, 0.95f, 0.95f }, { 0.7f, 0.7f, 0.7f } };
    for (u32 c = 0; c < 3; ++c)
    {
        tint[c] = PATTERN[variant % 8][c];
    }
}
}  // namespace

bool CreateModelShowcase(
    StressScene& scene,
    const std::vector<const ModelAsset*>& models,
    const StressDesc& desc,
    f32 aspect
)
{
    scene = StressScene{};
    if (models.empty())
    {
        return false;
    }
    scene.m_Meshes = CreateMeshTable();
    scene.m_Materials = CreateMaterialTable();
    const u32 variants = std::max(desc.m_MaterialVariantCount, 1u);
    // Per model: a mesh per primitive, a material per (model material, tint variant) plus one default per variant.
    struct ModelHandles
    {
        std::vector<MeshHandle> m_Meshes;
        std::vector<MaterialHandle>
            m_Materials;  // [(material index) * variants + variant]; the last block is the default
        core::Affine m_NormalizingTransform;
    };
    std::vector<ModelHandles> handles(models.size());
    for (size_t m = 0; m < models.size(); ++m)
    {
        const ModelAsset& model = *models[m];
        handles[m].m_NormalizingTransform = NormalizingTransform(model);
        for (const ModelPrimitive& primitive : model.m_Primitives)
        {
            const MeshHandle mesh = AddMesh(scene.m_Meshes, primitive.m_Mesh);
            if (core::IsInvalidHandle(mesh))
            {
                return false;
            }
            handles[m].m_Meshes.push_back(mesh);
        }
        for (size_t material = 0; material <= model.m_Materials.size(); ++material)
        {
            for (u32 variant = 0; variant < variants; ++variant)
            {
                MaterialRecord record;
                if (material < model.m_Materials.size())
                {
                    const ModelMaterial& source = model.m_Materials[material];
                    f32 tint[3];
                    TintFor(variant, tint);
                    for (u32 c = 0; c < 3; ++c)
                    {
                        record.m_BaseColor[c] = source.m_BaseColor[c] * tint[c];
                    }
                    record.m_Metallic = source.m_Metallic;
                    record.m_Roughness = source.m_Roughness;
                }
                const MaterialHandle handle = AddMaterial(scene.m_Materials, record);
                if (core::IsInvalidHandle(handle))
                {
                    return false;
                }
                handles[m].m_Materials.push_back(handle);
            }
        }
    }
    scene.m_SourceInstances = GenerateStressInstances(desc);
    scene.m_Instances = {};
    std::vector<core::Affine> composed;
    for (size_t k = 0; k < scene.m_SourceInstances.size(); ++k)
    {
        const StressInstance& placement = scene.m_SourceInstances[k];
        const size_t modelIndex = k % models.size();
        const ModelAsset& model = *models[modelIndex];
        const ModelHandles& modelHandles = handles[modelIndex];
        const u32 variant = placement.m_Material % variants;
        const core::Affine outer = core::Compose(placement.m_WorldFromLocal, modelHandles.m_NormalizingTransform);
        // Scene transform propagation: the placement (parent) applied to every node transform of the model in one batch.
        composed.resize(model.m_Instances.size());
        for (size_t n = 0; n < model.m_Instances.size(); ++n)
        {
            composed[n] = model.m_Instances[n].m_WorldFromLocal;
        }
        core::ComposeAffines(outer, composed.data(), static_cast<u32>(composed.size()), composed.data());
        size_t nodeIndex = 0;
        for (const ModelInstance& instance : model.m_Instances)
        {
            const u32 materialIndex = instance.m_Material != NO_INDEX
                                          ? instance.m_Material
                                          : model.m_Primitives[instance.m_Primitive].m_Material;
            const u32 block = materialIndex != NO_INDEX && materialIndex < model.m_Materials.size()
                                  ? materialIndex
                                  : static_cast<u32>(model.m_Materials.size());
            AddInstance
            (
                scene.m_Instances,
                scene.m_Meshes,
                { .m_Mesh = modelHandles.m_Meshes[instance.m_Primitive],
                  .m_Material = modelHandles.m_Materials[block * variants + variant],
                  .m_WorldFromLocal = composed[nodeIndex++] }
            );
        }
    }
    const StressCameraState camera = MakeStressCamera(desc.m_InstanceCount, desc.m_Spacing, aspect, 0.0f);
    scene.m_ViewProjection = camera.m_ViewProjection;
    scene.m_CameraPosition = camera.m_Position;
    scene.m_FarDistance = camera.m_FarDistance;
    return true;
}
}  // namespace render
