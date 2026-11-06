// source/render/ModelAsset.cpp
#include "ModelAsset.h"

#include <cmath>

namespace render
{
void ComputeModelBounds(ModelAsset& model)
{
    if (model.m_Instances.empty())
    {
        model.m_BoundingSphere = {};
        return;
    }
    core::Vec3 low = { 1e30f, 1e30f, 1e30f };
    core::Vec3 high = { -1e30f, -1e30f, -1e30f };
    for (const ModelInstance& instance : model.m_Instances)
    {
        const core::Sphere sphere = TransformSphere
        (
            model.m_Primitives[instance.m_Primitive].m_Mesh.m_BoundingSphere,
            instance.m_WorldFromLocal
        );
        low = { std::fmin(low.m_X, sphere.m_Center.m_X - sphere.m_Radius),
                std::fmin(low.m_Y, sphere.m_Center.m_Y - sphere.m_Radius),
                std::fmin(low.m_Z, sphere.m_Center.m_Z - sphere.m_Radius) };
        high = { std::fmax(high.m_X, sphere.m_Center.m_X + sphere.m_Radius),
                 std::fmax(high.m_Y, sphere.m_Center.m_Y + sphere.m_Radius),
                 std::fmax(high.m_Z, sphere.m_Center.m_Z + sphere.m_Radius) };
    }
    const core::Vec3 centre = (low + high) * 0.5f;
    f32 radius = 0.0f;
    for (const ModelInstance& instance : model.m_Instances)
    {
        const core::Sphere sphere = TransformSphere
        (
            model.m_Primitives[instance.m_Primitive].m_Mesh.m_BoundingSphere,
            instance.m_WorldFromLocal
        );
        radius = std::fmax(radius, Length(sphere.m_Center - centre) + sphere.m_Radius);
    }
    model.m_BoundingSphere = { .m_Center = centre, .m_Radius = radius };
}

ModelAsset MakeLitGridModel(u32 columns, u32 rows)
{
    constexpr f32 GRID_SPACING = 1.15f;  // MakeMaterialGridModel's sphere spacing
    constexpr f32 SPHERE_RADIUS = 0.5f;
    constexpr f32 GROUND_CLEARANCE = 0.25f;  // between the lowest sphere and the ground
    constexpr f32 GROUND_SIZE = 10.0f;
    constexpr f32 CUBE_SIZE = 0.9f;
    constexpr f32 CUBE_YAW = 0.5f;
    constexpr f32 CUBE_FRONT_OFFSET = 1.8f;  // towards the camera from the plane of the spheres
    ModelAsset model = MakeMaterialGridModel(columns, rows);
    model.m_Name = "lit material grid";
    const f32 groundHeight = -(0.5f * static_cast<f32>(rows - 1) * GRID_SPACING + SPHERE_RADIUS + GROUND_CLEARANCE);
    const u32 planePrimitive = static_cast<u32>(model.m_Primitives.size());
    model.m_Primitives.push_back({ .m_Mesh = MakeMesh(MeshShape::PLANE), .m_Material = NO_INDEX });
    const u32 cubePrimitive = static_cast<u32>(model.m_Primitives.size());
    model.m_Primitives.push_back({ .m_Mesh = MakeMesh(MeshShape::CUBE), .m_Material = NO_INDEX });
    ModelMaterial ground;
    ground.m_Name = "ground";
    ground.m_BaseColor[0] = ground.m_BaseColor[1] = ground.m_BaseColor[2] = 0.15f;
    ground.m_Metallic = 0.0f;
    ground.m_Roughness = 0.9f;
    ground.m_IsDoubleSided = true;
    const u32 groundMaterial = static_cast<u32>(model.m_Materials.size());
    model.m_Materials.push_back(ground);
    ModelMaterial block = ground;
    block.m_Name = "block";
    block.m_BaseColor[0] = 0.25f;
    block.m_BaseColor[1] = 0.45f;
    block.m_BaseColor[2] = 0.85f;
    block.m_Roughness = 0.5f;
    const u32 blockMaterial = static_cast<u32>(model.m_Materials.size());
    model.m_Materials.push_back(block);
    model.m_Instances.push_back({ .m_Primitive = planePrimitive,
                                  .m_Material = groundMaterial,
                                  .m_WorldFromLocal = core::MakeAffine({ 0.0f, groundHeight, 0.0f }, 0.0f, GROUND_SIZE) });
    model.m_Instances.push_back(
        { .m_Primitive = cubePrimitive,
          .m_Material = blockMaterial,
          .m_WorldFromLocal = core::MakeAffine({ 0.0f, groundHeight + 0.5f * CUBE_SIZE, CUBE_FRONT_OFFSET }, CUBE_YAW, CUBE_SIZE) }
    );
    ComputeModelBounds(model);
    return model;
}

ModelAsset MakeMaterialGridModel(u32 columns, u32 rows)
{
    constexpr f32 SPACING = 1.15f;
    constexpr f32 MIN_ROUGHNESS = 0.05f;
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
            material.m_Roughness = MIN_ROUGHNESS + (1.0f - MIN_ROUGHNESS) * roughnessT;
            const u32 materialIndex = static_cast<u32>(model.m_Materials.size());
            model.m_Materials.push_back(material);
            ModelInstance instance;
            instance.m_Primitive = 0;
            instance.m_Material = materialIndex;
            instance.m_WorldFromLocal = core::MakeAffine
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
