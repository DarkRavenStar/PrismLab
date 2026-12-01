// Source/Render/Shaders/ForwardPacked.hlsl
// The fixed forward vertex shader for the 32-byte packed instance record (Renderer::m_UsesPackedInstances): the same result
// as Forward.hlsl VSMain up to half precision in the linear part, and it pairs with the same pixel shader (Forward.hlsl
// PSMain). Same resource slots as VSMain: instances t0/space0, frame constants b0/space1.
//
// shader: VSMainPacked vs

#include "ForwardInterface.hlsli"

// InstancePackedGpu (RenderTables.h): m_LinearHalves[4] (m00 m01 | m02 m10 | m11 m12 | m20 m21, low half first), m_Translation,
// m_LastLinearAndMaterial (m22 low, material id high). metagen writes it to GpuStructs.generated.hlsli.
#include "GpuStructs.generated.hlsli"

[[vk::binding(0, 0)]] StructuredBuffer<InstancePackedGpu> g_PackedInstances : register(t0, space0);
[[vk::binding(0, 1)]] ConstantBuffer<FrameConstants> g_Frame : register(b0, space1);

static const uint MATERIAL_SHIFT = 16;
static const uint LOW_HALF_MASK = 0xffffu;

VertexOutput VSMainPacked(VertexInput input)
{
    const InstancePackedGpu instance = g_PackedInstances[input.instanceRow];
    const float2 m00m01 = f16tof32(uint2(instance.m_LinearHalves[0], instance.m_LinearHalves[0] >> 16));
    const float2 m02m10 = f16tof32(uint2(instance.m_LinearHalves[1], instance.m_LinearHalves[1] >> 16));
    const float2 m11m12 = f16tof32(uint2(instance.m_LinearHalves[2], instance.m_LinearHalves[2] >> 16));
    const float2 m20m21 = f16tof32(uint2(instance.m_LinearHalves[3], instance.m_LinearHalves[3] >> 16));
    const float m22 = f16tof32(instance.m_LastLinearAndMaterial & LOW_HALF_MASK);
    const float3 row0 = float3(m00m01, m02m10.x);
    const float3 row1 = float3(m02m10.y, m11m12);
    const float3 row2 = float3(m20m21, m22);
    const float3 translation = float3(instance.m_Translation[0], instance.m_Translation[1], instance.m_Translation[2]);
    const float3 world = float3(dot(row0, input.position), dot(row1, input.position), dot(row2, input.position)) + translation;
    // Rotation and uniform scale only: the normal uses the same linear part and is renormalized by the pixel shader.
    const float3 normal = float3(dot(row0, input.normal), dot(row1, input.normal), dot(row2, input.normal));
    VertexOutput output;
    output.clip = mul(g_Frame.viewProjection, float4(world, 1.0));
    output.worldPosition = world;
    output.worldNormal = normal;
    output.material = instance.m_LastLinearAndMaterial >> MATERIAL_SHIFT;
    return output;
}
