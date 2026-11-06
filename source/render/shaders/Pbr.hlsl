// source/render/shaders/Pbr.hlsl
// Metallic-roughness PBR with image based lighting, for the model viewer (ModelViewer.h): glTF material textures, the
// environment as irradiance (9 spherical-harmonics coefficients), a GGX-prefiltered specular cube map and the split-sum BRDF
// table, then exposure, a filmic tone curve and display gamma (the colour target is plain UNORM).
// Resource slots follow the SDL GPU convention: vertex uniforms b0/space1 (set 1); fragment samplers t/s space2 (set 2),
// fragment uniforms b/space3 (set 3).
//
// shader: VSModel vs
// shader: PSModel ps
// shader: VSShadow vs
// shader: PSShadow ps
// shader: VSBackground vs
// shader: PSBackground ps

#include "PbrLighting.hlsli"

struct ViewConstantsVertex
{
    row_major float4x4 viewProjection;
    row_major float4x4 inverseViewProjection;
    float4 worldRow0;  // 3x4 world-from-local, translation in .w
    float4 worldRow1;
    float4 worldRow2;
    float4 normalRow0;  // rows of the inverse transpose of the linear part
    float4 normalRow1;
    float4 normalRow2;
};

struct MaterialConstants
{
    float4 baseColor;
    float4 metallicRoughnessNormalOcclusion;  // x metallic, y roughness, z normal scale, w occlusion strength
    float4 emissiveCutoff;  // rgb emissive factor, w alpha cutoff (negative = opaque)
};

[[vk::binding(0, 1)]] ConstantBuffer<ViewConstantsVertex> g_View : register(b0, space1);
[[vk::binding(1, 3)]] ConstantBuffer<MaterialConstants> g_Material : register(b1, space3);

[[vk::combinedImageSampler]] Texture2D g_BaseColor : register(t0, space2);
[[vk::combinedImageSampler]] SamplerState g_BaseColorSampler : register(s0, space2);
[[vk::combinedImageSampler]] Texture2D g_MetallicRoughness : register(t1, space2);
[[vk::combinedImageSampler]] SamplerState g_MetallicRoughnessSampler : register(s1, space2);
[[vk::combinedImageSampler]] Texture2D g_Normal : register(t2, space2);
[[vk::combinedImageSampler]] SamplerState g_NormalSampler : register(s2, space2);
[[vk::combinedImageSampler]] Texture2D g_Occlusion : register(t3, space2);
[[vk::combinedImageSampler]] SamplerState g_OcclusionSampler : register(s3, space2);
[[vk::combinedImageSampler]] Texture2D g_Emissive : register(t4, space2);
[[vk::combinedImageSampler]] SamplerState g_EmissiveSampler : register(s4, space2);
struct VertexInput
{
    float3 position : TEXCOORD0;
    float3 normal : TEXCOORD1;
    float2 uv : TEXCOORD2;
};

struct VertexOutput
{
    float4 clip : SV_Position;
    float3 worldPosition : TEXCOORD0;
    float3 worldNormal : TEXCOORD1;
    float2 uv : TEXCOORD2;
};

VertexOutput VSModel(VertexInput input)
{
    const float4 local = float4(input.position, 1.0);
    const float3 world = float3(dot(g_View.worldRow0, local), dot(g_View.worldRow1, local), dot(g_View.worldRow2, local));
    const float3 normal = float3(dot(g_View.normalRow0.xyz, input.normal), dot(g_View.normalRow1.xyz, input.normal), dot(g_View.normalRow2.xyz, input.normal));
    VertexOutput output;
    output.clip = mul(g_View.viewProjection, float4(world, 1.0));
    output.worldPosition = world;
    output.worldNormal = normal;
    output.uv = input.uv;
    return output;
}

// Surface normal with the normal map applied; the tangent frame comes from screen-space derivatives of position and uv, so
// the vertex format needs no tangents (glTF says to do this when a file has none).
float3 PerturbedNormal(float3 geometricNormal, float3 worldPosition, float2 uv, float2 tangentSample, float scale)
{
    const float3 positionDx = ddx(worldPosition);
    const float3 positionDy = ddy(worldPosition);
    const float2 uvDx = ddx(uv);
    const float2 uvDy = ddy(uv);
    const float determinant = uvDx.x * uvDy.y - uvDy.x * uvDx.y;
    float3 tangent = (uvDy.y * positionDx - uvDx.y * positionDy) / (abs(determinant) > 1e-12 ? determinant : 1e-12);
    tangent = normalize(tangent - geometricNormal * dot(geometricNormal, tangent));
    const float3 bitangent = cross(geometricNormal, tangent);
    const float3 local = float3(tangentSample * scale, sqrt(saturate(1.0 - dot(tangentSample * scale, tangentSample * scale))));
    return normalize(tangent * local.x + bitangent * local.y + geometricNormal * local.z);
}

float4 PSModel(VertexOutput input) : SV_Target0
{
    // base colour and emissive textures are sRGB formats: the sampler already returns linear values
    const float4 baseSample = g_BaseColor.Sample(g_BaseColorSampler, input.uv);
    const float4 baseColor = baseSample * g_Material.baseColor;
    if (g_Material.emissiveCutoff.w >= 0.0 && baseColor.a < g_Material.emissiveCutoff.w)
    {
        discard;
    }
    const float4 metalRoughSample = g_MetallicRoughness.Sample(g_MetallicRoughnessSampler, input.uv);
    const float metallic = saturate(metalRoughSample.b * g_Material.metallicRoughnessNormalOcclusion.x);
    const float roughness = clamp(metalRoughSample.g * g_Material.metallicRoughnessNormalOcclusion.y, 0.04, 1.0);
    const float occlusion = lerp(1.0, g_Occlusion.Sample(g_OcclusionSampler, input.uv).r, g_Material.metallicRoughnessNormalOcclusion.w);
    const float3 emissive = g_Emissive.Sample(g_EmissiveSampler, input.uv).rgb * g_Material.emissiveCutoff.rgb;

    float3 geometricNormal = normalize(input.worldNormal);
    const float3 view = normalize(g_Frame.cameraPosition.xyz - input.worldPosition);
    if (dot(geometricNormal, view) < 0.0)
    {
        geometricNormal = -geometricNormal;  // double-sided surfaces: shade the side that faces the camera
    }
    const float2 normalSample = g_Normal.Sample(g_NormalSampler, input.uv).xy * 2.0 - 1.0;
    const float3 normal = PerturbedNormal(geometricNormal, input.worldPosition, input.uv, normalSample, g_Material.metallicRoughnessNormalOcclusion.z);

    const float3 color = ShadePbr(baseColor.rgb, metallic, roughness, 0.04, input.worldPosition, normal, view, occlusion, emissive);
    return float4(ToDisplay(color), 1.0);
}

// Shadow pass: the model's vertex transform with the light's view-projection (the viewer pushes that matrix as g_View.viewProjection).
float4 VSShadow(VertexInput input) : SV_Position
{
    const float4 local = float4(input.position, 1.0);
    const float3 world = float3(dot(g_View.worldRow0, local), dot(g_View.worldRow1, local), dot(g_View.worldRow2, local));
    return mul(g_View.viewProjection, float4(world, 1.0));
}

// Depth only: the rasteriser writes the depth, the shader has nothing to return.
void PSShadow()
{
}

struct BackgroundOutput
{
    float4 clip : SV_Position;
    float3 direction : TEXCOORD0;  // world-space view ray, interpolated
};

// One triangle that covers the screen, from the vertex index alone. The view ray is computed here, in the vertex stage:
// the view constants live in the vertex stage's uniform set (SDL), the pixel stage cannot read them.
BackgroundOutput VSBackground(uint vertexIndex : SV_VertexID)
{
    const float2 corner = float2((vertexIndex << 1) & 2, vertexIndex & 2);
    const float2 ndc = corner * 2.0 - 1.0;
    const float4 far = mul(g_View.inverseViewProjection, float4(ndc, 1.0, 1.0));
    const float4 near = mul(g_View.inverseViewProjection, float4(ndc, 0.0, 1.0));
    BackgroundOutput output;
    output.clip = float4(ndc, 1.0, 1.0);
    output.direction = far.xyz / far.w - near.xyz / near.w;
    return output;
}

float4 PSBackground(BackgroundOutput input) : SV_Target0
{
    return float4(ToDisplay(g_Specular.SampleLevel(g_SpecularSampler, normalize(input.direction), 0).rgb), 1.0);
}
