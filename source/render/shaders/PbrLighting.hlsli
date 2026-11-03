// source/render/shaders/PbrLighting.hlsli
// Image based lighting shared by Pbr.hlsl (glTF materials) and the material-graph pixel shader that the model viewer builds at
// run time (ModelViewer.cpp prepends this file's text to the generated material HLSL, so it must stay free of #include).
// Fragment resources, SDL GPU convention: constants set 3, samplers set 2. A user of this file may define PRISMLAB_PBR_FRAME_REGISTER /
// PRISMLAB_PBR_FRAME_BINDING (default b0 / 0) before including it, when slot 0 is taken by another constant buffer.

static const float PI = 3.14159265;

#ifndef PRISMLAB_PBR_FRAME_REGISTER
#define PRISMLAB_PBR_FRAME_REGISTER b0
#define PRISMLAB_PBR_FRAME_BINDING 0
#endif

struct FrameConstantsFragment
{
    float4 cameraPosition;
    float4 sh[9];  // irradiance / pi, rgb in xyz (Ibl.h BuildIbl)
    float4 exposureAndSpecularMip;  // x exposure, y highest specular mip, z unused, w unused
};

[[vk::binding(PRISMLAB_PBR_FRAME_BINDING, 3)]] ConstantBuffer<FrameConstantsFragment> g_Frame : register(PRISMLAB_PBR_FRAME_REGISTER, space3);
[[vk::combinedImageSampler]] TextureCube<float4> g_Specular : register(t5, space2);
[[vk::combinedImageSampler]] SamplerState g_SpecularSampler : register(s5, space2);
[[vk::combinedImageSampler]] Texture2D g_BrdfLut : register(t6, space2);
[[vk::combinedImageSampler]] SamplerState g_BrdfLutSampler : register(s6, space2);

float3 IrradianceFromSh(float3 n)
{
    float3 result = g_Frame.sh[0].xyz * 0.282095;
    result += g_Frame.sh[1].xyz * (0.488603 * n.y);
    result += g_Frame.sh[2].xyz * (0.488603 * n.z);
    result += g_Frame.sh[3].xyz * (0.488603 * n.x);
    result += g_Frame.sh[4].xyz * (1.092548 * n.x * n.y);
    result += g_Frame.sh[5].xyz * (1.092548 * n.y * n.z);
    result += g_Frame.sh[6].xyz * (0.315392 * (3.0 * n.z * n.z - 1.0));
    result += g_Frame.sh[7].xyz * (1.092548 * n.x * n.z);
    result += g_Frame.sh[8].xyz * (0.546274 * (n.x * n.x - n.y * n.y));
    return max(result, 0.0);
}

// Narkowicz's fit of the ACES filmic curve.
float3 ToneMap(float3 color)
{
    return saturate((color * (2.51 * color + 0.03)) / (color * (2.43 * color + 0.59) + 0.14));
}

float3 ToDisplay(float3 linearColor)
{
    return pow(ToneMap(linearColor * g_Frame.exposureAndSpecularMip.x), 1.0 / 2.2);
}


// Lighting of one surface point: diffuse from the SH irradiance, specular from the prefiltered cube and the BRDF table
// (split sum), times occlusion, plus emission. `f0Dielectric` is the reflectance at normal incidence of non-metals (0.04 for
// glTF, derived from the index of refraction by the material graph). Returns linear radiance before exposure.
float3 ShadePbr(float3 baseColor, float metallic, float roughness, float f0Dielectric, float3 normal, float3 view, float occlusion, float3 emissive)
{
    const float normalDotView = max(dot(normal, view), 1e-4);
    const float3 f0 = lerp(float3(f0Dielectric, f0Dielectric, f0Dielectric), baseColor, metallic);
    const float3 diffuseColor = baseColor * (1.0 - metallic);
    const float3 irradiance = IrradianceFromSh(normal);
    const float3 reflection = reflect(-view, normal);
    const float3 prefiltered = g_Specular.SampleLevel(g_SpecularSampler, reflection, roughness * g_Frame.exposureAndSpecularMip.y).rgb;
    const float2 brdf = g_BrdfLut.SampleLevel(g_BrdfLutSampler, float2(roughness, normalDotView), 0).rg;
    const float3 specular = prefiltered * (f0 * brdf.x + brdf.y);
    return (diffuseColor * irradiance + specular) * occlusion + emissive;
}
