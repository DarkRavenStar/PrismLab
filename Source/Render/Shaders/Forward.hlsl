// Source/Render/Shaders/Forward.hlsl
// Fixed forward shader (until Source/Material generates HLSL): instanced geometry, one directional light, a
// small metallic/roughness BRDF. One source for both backends: DXC compiles it to DXIL (Direct3D 12) and SPIR-V (Vulkan
// 1.1). Resource slots follow the SDL GPU convention: vertex storage t0/space0 (set 0), vertex uniforms b0/space1 (set 1),
// fragment storage t0/space2 (set 2), fragment uniforms b0/space3 (set 3).
//
// shader: VSMain vs
// shader: PSMain ps

#include "ForwardShading.hlsli"

// InstanceGpu (m_Row0..m_Row2: the 3x4 world-from-local transform, translation in .w; m_Material) and MaterialGpu
// (m_BaseColorMetallic, m_RoughnessPadding) come from the C++ structs in SceneTables.h: metagen writes them to GpuStructs.hlsli.
#include "GpuStructs.hlsli"

[[vk::binding(0, 0)]] StructuredBuffer<InstanceGpu> g_Instances : register(t0, space0);

struct FrameConstants
{
    row_major float4x4 viewProjection;
    float4 cameraPosition;
    float4 lightDirection;  // direction the light travels
    float4 lightColor;
    float4 ambientColor;
};

// The same constants are pushed to both stages; SDL puts fragment uniforms in a different set / space than vertex ones.
[[vk::binding(0, 1)]] ConstantBuffer<FrameConstants> g_Frame : register(b0, space1);
[[vk::binding(0, 3)]] ConstantBuffer<FrameConstants> g_FrameFragment : register(b0, space3);
[[vk::binding(0, 2)]] StructuredBuffer<MaterialGpu> g_Materials : register(t0, space2);

struct VertexInput
{
    float3 position : TEXCOORD0;
    float3 normal : TEXCOORD1;
    float2 uv : TEXCOORD2;
    uint instanceRow : TEXCOORD3;
};

struct VertexOutput
{
    float4 clip : SV_Position;
    float3 worldPosition : TEXCOORD0;
    float3 worldNormal : TEXCOORD1;
    nointerpolation uint material : TEXCOORD2;
};

VertexOutput VSMain(VertexInput input)
{
    const InstanceGpu instance = g_Instances[input.instanceRow];
    const float4 local = float4(input.position, 1.0);
    const float3 world = float3(dot(instance.m_Row0, local), dot(instance.m_Row1, local), dot(instance.m_Row2, local));
    // Rotation and uniform scale only: the normal uses the same linear part and is renormalized.
    const float3 normal = float3(dot(instance.m_Row0.xyz, input.normal), dot(instance.m_Row1.xyz, input.normal), dot(instance.m_Row2.xyz, input.normal));
    VertexOutput output;
    output.clip = mul(g_Frame.viewProjection, float4(world, 1.0));
    output.worldPosition = world;
    output.worldNormal = normal;
    output.material = instance.m_Material;
    return output;
}

float4 PSMain(VertexOutput input) : SV_Target0
{
    const MaterialGpu material = g_Materials[input.material];
    return ShadeForward
    (
        material.m_BaseColorMetallic.rgb,
        material.m_BaseColorMetallic.a,
        material.m_RoughnessPadding.x,
        input.worldNormal,
        input.worldPosition,
        g_FrameFragment.cameraPosition.xyz,
        g_FrameFragment.lightDirection.xyz,
        g_FrameFragment.lightColor.rgb,
        g_FrameFragment.ambientColor.rgb
    );
}
