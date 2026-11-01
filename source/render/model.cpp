// source/render/model.cpp
#include "model.h"

#include <cmath>

namespace render
{
void ComputeModelBounds(ModelAsset& model)
{
    if (model.m_Instances.empty())
    {
        model.m_Bounds = {};
        return;
    }
    Vec3 low = { 1e30f, 1e30f, 1e30f };
    Vec3 high = { -1e30f, -1e30f, -1e30f };
    for (const ModelInstance& instance : model.m_Instances)
    {
        const Sphere sphere =
            TransformSphere(model.m_Primitives[instance.m_Primitive].m_Mesh.m_Bounds, instance.m_World);
        low = { std::fmin(low.m_X, sphere.m_Center.m_X - sphere.m_Radius),
                std::fmin(low.m_Y, sphere.m_Center.m_Y - sphere.m_Radius),
                std::fmin(low.m_Z, sphere.m_Center.m_Z - sphere.m_Radius) };
        high = { std::fmax(high.m_X, sphere.m_Center.m_X + sphere.m_Radius),
                 std::fmax(high.m_Y, sphere.m_Center.m_Y + sphere.m_Radius),
                 std::fmax(high.m_Z, sphere.m_Center.m_Z + sphere.m_Radius) };
    }
    const Vec3 centre = (low + high) * 0.5f;
    f32 radius = 0.0f;
    for (const ModelInstance& instance : model.m_Instances)
    {
        const Sphere sphere =
            TransformSphere(model.m_Primitives[instance.m_Primitive].m_Mesh.m_Bounds, instance.m_World);
        radius = std::fmax(radius, Length(sphere.m_Center - centre) + sphere.m_Radius);
    }
    model.m_Bounds = { .m_Center = centre, .m_Radius = radius };
}

ModelAsset MakeMaterialGridModel(u32 columns, u32 rows)
{
    constexpr f32 SPACING = 1.15f;
    constexpr f32 ROUGHNESS_LOW = 0.05f;
    ModelAsset model;
    model.m_Name = "material grid";
    model.m_Primitives.push_back({ .m_Mesh = MakeMesh(MeshShape::SPHERE, 2), .m_Material = NO_INDEX });
    for (u32 row = 0; row < rows; ++row)
    {
        for (u32 column = 0; column < columns; ++column)
        {
            const f32 roughnessT = columns > 1 ? static_cast<f32>(column) / static_cast<f32>(columns - 1) : 0.5f;
            const f32 metallicT = rows > 1 ? static_cast<f32>(row) / static_cast<f32>(rows - 1) : 0.0f;
            ModelMaterial material;
            material.m_Name = "grid";
            material.m_BaseColor[0] = 0.9f;
            material.m_BaseColor[1] = 0.35f;
            material.m_BaseColor[2] = 0.2f;
            material.m_Metallic = metallicT;
            material.m_Roughness = ROUGHNESS_LOW + (1.0f - ROUGHNESS_LOW) * roughnessT;
            const u32 materialIndex = static_cast<u32>(model.m_Materials.size());
            model.m_Materials.push_back(material);
            ModelInstance instance;
            instance.m_Primitive = 0;
            instance.m_Material = materialIndex;
            instance.m_World = MakeAffine
            (
                {
                    (static_cast<f32>(column) - 0.5f * static_cast<f32>(columns - 1)) * SPACING,
                    (0.5f * static_cast<f32>(rows - 1) - static_cast<f32>(row)) * SPACING,
                    0.0f,
                },
                0.0f,
                1.0f
            );
            model.m_Instances.push_back(instance);
        }
    }
    ComputeModelBounds(model);
    return model;
}
}  // namespace render
