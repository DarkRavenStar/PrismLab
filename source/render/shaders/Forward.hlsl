// source/render/shaders/Forward.hlsl
// Fixed forward shader (until source/material generates HLSL): instanced geometry, one directional light, a
// small metallic/roughness BRDF. One source for both backends: DXC compiles it to DXIL (Direct3D 12) and SPIR-V (Vulkan
// 1.1). Resource slots follow the SDL GPU convention: vertex storage t0/space0 (set 0), vertex uniforms b0/space1 (set 1),
// fragment storage t0/space2 (set 2), fragment uniforms b0/space3 (set 3).
//
// shader: VSMain vs
// shader: PSMain ps

struct InstanceGpu
{
    float4 row0;  // 3x4 world-from-local transform, translation in .w
    float4 row1;
    float4 row2;
    uint material;
    uint3 pad;
};

struct MaterialGpu
{
    float4 baseColorMetallic;
    float4 roughnessPadding;
};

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
    const float3 world = float3(dot(instance.row0, local), dot(instance.row1, local), dot(instance.row2, local));
    // Rotation and uniform scale only: the normal uses the same linear part and is renormalized.
    const float3 normal = float3(dot(instance.row0.xyz, input.normal), dot(instance.row1.xyz, input.normal), dot(instance.row2.xyz, input.normal));
    VertexOutput output;
    output.clip = mul(g_Frame.viewProjection, float4(world, 1.0));
    output.worldPosition = world;
    output.worldNormal = normal;
    output.material = instance.material;
    return output;
}

static const float PI = 3.14159265;

float4 PSMain(VertexOutput input) : SV_Target0
{
    const MaterialGpu material = g_Materials[input.material];
    const float3 baseColor = material.baseColorMetallic.rgb;
    const float metallic = material.baseColorMetallic.a;
    const float roughness = clamp(material.roughnessPadding.x, 0.04, 1.0);

    const float3 n = normalize(input.worldNormal);
    const float3 v = normalize(g_FrameFragment.cameraPosition.xyz - input.worldPosition);
    const float3 l = normalize(-g_FrameFragment.lightDirection.xyz);
    const float3 h = normalize(v + l);
    const float nl = saturate(dot(n, l));
    const float nv = max(dot(n, v), 1e-4);
    const float nh = saturate(dot(n, h));
    const float vh = saturate(dot(v, h));

    // GGX distribution, Smith-Schlick visibility, Schlick Fresnel.
    const float a = roughness * roughness;
    const float a2 = a * a;
    const float d = nh * nh * (a2 - 1.0) + 1.0;
    const float distribution = a2 / (PI * d * d);
    const float k = (roughness + 1.0) * (roughness + 1.0) / 8.0;
    const float visibility = (nv / (nv * (1.0 - k) + k)) * (nl / (nl * (1.0 - k) + k));
    const float3 f0 = lerp(float3(0.04, 0.04, 0.04), baseColor, metallic);
    const float3 fresnel = f0 + (1.0 - f0) * pow(1.0 - vh, 5.0);
    const float3 specular = distribution * visibility * fresnel / max(4.0 * nv * nl, 1e-4);
    const float3 diffuse = (1.0 - fresnel) * (1.0 - metallic) * baseColor / PI;

    const float hemisphere = 0.5 + 0.5 * n.y;
    float3 color = (diffuse + specular) * g_FrameFragment.lightColor.rgb * nl;
    color += g_FrameFragment.ambientColor.rgb * baseColor * hemisphere * (1.0 - 0.5 * metallic);
    return float4(pow(saturate(color), 1.0 / 2.2), 1.0);  // linear to display gamma (the target is plain UNORM)
}
