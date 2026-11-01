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
}  // namespace render
