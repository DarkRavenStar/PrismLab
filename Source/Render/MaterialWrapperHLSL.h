// Source/Render/MaterialWrapperHLSL.h

#pragma once

namespace render
{
	// Appended to the generated material HLSL. Uses MaterialInputs / MaterialSurface / EvaluateMaterial from it. Both stages of
	// the lit pass and the dump pass live in one text; DXC compiles one entry point at a time and drops what it does not use.
	inline constexpr const char* MATERIAL_WRAPPER_HLSL = R"(
// ---------------------------------------------------------------- renderer wrapper (Source/Render/MaterialProgram.cpp)
struct InstanceGPU
{
    float4 row0;
    float4 row1;
    float4 row2;
    uint material;
    uint3 pad;
};

struct FrameConstants
{
    row_major float4x4 viewProjection;
    float4 cameraPosition;
    float4 lightDirection;
    float4 lightColor;
    float4 ambientColor;
};

[[vk::binding(0, 0)]] StructuredBuffer<InstanceGPU> g_Instances : register(t0, space0);
// A cbuffer around the struct preserves its matrix layout in both DXC and glslang.
[[vk::binding(0, 1)]] cbuffer FrameBlock : register(b0, space1) { FrameConstants g_Frame; };
[[vk::binding(1, 3)]] cbuffer FragmentBlock : register(b1, space3) { FrameConstants g_FrameFragment; };

struct LitVertexInput
{
    float3 position : TEXCOORD0;
    float3 normal : TEXCOORD1;
    float2 uv : TEXCOORD2;
    uint instanceRow : TEXCOORD3;
};

struct LitVaryings
{
    float4 clip : SV_Position;
    float3 worldPosition : TEXCOORD0;
    float3 worldNormal : TEXCOORD1;
    float2 uv : TEXCOORD2;
};

LitVaryings VSLit(LitVertexInput input)
{
    const InstanceGPU instance = g_Instances[input.instanceRow];
    const float4 local = float4(input.position, 1.0);
    const float3 world = float3(dot(instance.row0, local), dot(instance.row1, local), dot(instance.row2, local));
	// Rotation and uniform scale only (as Forward.hlsl): the normal uses the matrix's linear part.
    const float3 normal = float3(dot(instance.row0.xyz, input.normal), dot(instance.row1.xyz, input.normal), dot(instance.row2.xyz, input.normal));
    LitVaryings output;
    output.clip = mul(g_Frame.viewProjection, float4(world, 1.0));
    output.worldPosition = world;
    output.worldNormal = normal;
    output.uv = input.uv;
    return output;
}

static const float PI = 3.14159265;

// The alpha the lit pass writes. 1 for an opaque material; MaterialProgram.cpp (SurfaceAlphaDefine) puts the surface's
// geometry_opacity here for a blended one.
#ifndef PRISMLAB_SURFACE_ALPHA
#define PRISMLAB_SURFACE_ALPHA 1.0
#endif

// Same lighting as Source/Render/Shaders/ForwardShading.hlsli, fed by the evaluated material surface.
// The GGX, Fresnel and ambient terms repeat ShadeForward there; the difference is F0, taken from the material's IOR
// instead of 0.04. Change both together.
float4 MaterialPS(LitVaryings v) : SV_Target0
{
    MaterialInputs mi;
    mi.uv = v.uv;
    mi.normal = normalize(v.worldNormal);
    mi.position = v.worldPosition;
	const float3 toCamera = g_FrameFragment.cameraPosition.xyz - v.worldPosition;
    mi.view = toCamera * rsqrt(max(dot(toCamera, toCamera), 1e-8)); // finite when the camera sits on the point
    const MaterialSurface s = EvaluateMaterial(mi);

    const float3 baseColor = s.base_color;
    const float metallic = saturate(s.base_metalness);
    const float roughness = clamp(s.specular_roughness, 0.04, 1.0);
    const float ior = max(s.specular_ior, 1.0);
    const float f0Dielectric = ((ior - 1.0) / (ior + 1.0)) * ((ior - 1.0) / (ior + 1.0));
    const float3 n = dot(s.geometry_normal, s.geometry_normal) > 0.0 ? normalize(s.geometry_normal) : mi.normal;
    const float3 view = mi.view;
    const float3 l = normalize(-g_FrameFragment.lightDirection.xyz);
	const float3 halfSum = view + l;
    const float3 h = halfSum * rsqrt(max(dot(halfSum, halfSum), 1e-8)); // finite when the view is opposite the light
    const float nl = saturate(dot(n, l));
    const float nv = max(dot(n, view), 1e-4);
    const float nh = saturate(dot(n, h));
    const float vh = saturate(dot(view, h));
    const float a = roughness * roughness;
    const float a2 = a * a;
    const float d = nh * nh * (a2 - 1.0) + 1.0;
    const float distribution = a2 / (PI * d * d);
    const float k = (roughness + 1.0) * (roughness + 1.0) / 8.0;
    const float visibility = (nv / (nv * (1.0 - k) + k)) * (nl / (nl * (1.0 - k) + k));
    const float3 f0 = lerp(float3(f0Dielectric, f0Dielectric, f0Dielectric), baseColor, metallic);
    const float3 fresnel = f0 + (1.0 - f0) * pow(1.0 - vh, 5.0);
    const float3 specular = distribution * visibility * fresnel / max(4.0 * nv * nl, 1e-4);
    const float3 diffuse = (1.0 - fresnel) * (1.0 - metallic) * baseColor / PI;
    float3 color = (diffuse + specular) * g_FrameFragment.lightColor.rgb * nl;
    color += g_FrameFragment.ambientColor.rgb * baseColor * (0.5 + 0.5 * n.y) * (1.0 - 0.5 * metallic);
	// Emission has no upper limit and the preview has no tone mapper: scaled down as one colour it keeps its hue, where a
	// limit for each channel would make every strong glow white. Without emission nothing is scaled.
	color = saturate(color) + s.emission_color;
	color /= max(max(color.r, max(color.g, color.b)), 1.0);
    return float4(pow(saturate(color), 1.0 / 2.2), PRISMLAB_SURFACE_ALPHA);
}

// ---- surface dump: evaluates the material at a fixed point per pixel and writes the raw fields (RGBA32F), 4 modes.
cbuffer DumpConstants : register(b1, space3)
{
    float4 g_Dump;  // x = mode
};

struct DumpVaryings
{
    float4 position : SV_Position;
    float2 uv : TEXCOORD0;
};

DumpVaryings VSDump(uint id : SV_VertexID)
{
    DumpVaryings output;
    output.uv = float2((id << 1) & 2, id & 2);
    output.position = float4(output.uv * float2(2.0, -2.0) + float2(-1.0, 1.0), 0.0, 1.0);
    return output;
}

float4 DumpPS(DumpVaryings v) : SV_Target0
{
    MaterialInputs mi;
    mi.uv = v.uv;
    mi.normal = normalize(float3(v.uv.x - 0.5, v.uv.y - 0.5, 1.0));
    mi.position = float3(v.uv, 0.0);
    mi.view = normalize(float3(0.3, 0.2, 1.0));
    const MaterialSurface s = EvaluateMaterial(mi);
    const int mode = (int)g_Dump.x;
    if (mode == 0)
    {
        return float4(s.base_color, s.base_metalness);
    }
    if (mode == 1)
    {
        return float4(s.specular_roughness, s.specular_ior, s.geometry_opacity, s.emission_color.x);
    }
    if (mode == 2)
    {
        return float4(s.emission_color.y, s.emission_color.z, s.geometry_normal.x, s.geometry_normal.y);
    }
    return float4(s.geometry_normal.z, 0.0, 0.0, 0.0);
}
)";
} // namespace render
