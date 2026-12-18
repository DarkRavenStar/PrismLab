// Source/Render/Shaders/ForwardEnvironment.hlsl
// The forward renderer with an environment attached (Renderer.h SetRendererEnvironment): the instances of Forward.hlsl lit by
// image based lighting only (PBRLighting.hlsli), and the environment drawn behind them. Both write display values (exposure,
// filmic curve, sRGB) straight into the RGBA8 target. The surface pixel shader pairs with VSMain of Forward.hlsl.
// Resource slots (SDL GPU convention): specular cube t0 and BRDF table t1 in space2, materials t2/space2, fragment
// constants b0/space3, sky vertex constants b0/space1.
//
// shader: PSEnvironment ps
// shader: VSSky vs
// shader: PSSky ps

#define PRISMLAB_PBR_IBL_ONLY
#include "ForwardInterface.hlsli"
#include "GpuStructs.generated.hlsli"
#include "PBRLighting.hlsli"
#include "ToneMapping.hlsli"

[[vk::binding(2, 2)]] StructuredBuffer<MaterialGPU> g_Materials : register(t2, space2);

static const float DIELECTRIC_F0 = 0.04;
static const float MIN_ROUGHNESS = 0.04;
// Specular anti-aliasing: how much of the normal's change across a pixel widens the GGX lobe, and the most it may add to
// alpha squared. Distant instances are a few pixels wide and would sparkle without it.
static const float SPECULAR_AA_VARIANCE_SCALE = 0.25;
static const float SPECULAR_AA_MAX_KERNEL = 0.18;

float FilteredRoughness(float roughness, float3 normal)
{
	const float3 dx = ddx(normal);
	const float3 dy = ddy(normal);
	const float kernel = min(SPECULAR_AA_VARIANCE_SCALE * (dot(dx, dx) + dot(dy, dy)), SPECULAR_AA_MAX_KERNEL);

	const float alpha = roughness * roughness;

	return sqrt(sqrt(saturate(alpha * alpha + kernel)));
}

float4 ToDisplay(float3 radiance)
{
	return float4(EncodeSrgb(ToneMap(radiance * g_Frame.exposureAndSpecularMip.x)), 1.0);
}

float4 PSEnvironment(VertexOutput input)
	: SV_Target0
{
	const MaterialGPU material = g_Materials[input.material];
	const float3 normal = normalize(input.worldNormal);
	const float3 view = normalize(g_Frame.cameraPosition.xyz - input.worldPosition);
	const float roughness = FilteredRoughness(clamp(material.m_RoughnessOcclusionStrength.x, MIN_ROUGHNESS, 1.0), normal);

	return ToDisplay(ShadePbr
	(
		material.m_BaseColorMetallic.rgb,
		saturate(material.m_BaseColorMetallic.a),
		roughness,
		DIELECTRIC_F0,
		input.worldPosition,
		normal,
		view,
		1.0,
		float3(0.0, 0.0, 0.0)
	));
}

struct SkyConstants
{
	row_major float4x4 inverseViewProjection;
};

[[vk::binding(0, 1)]] ConstantBuffer<SkyConstants> g_Sky : register(b0, space1);

struct SkyOutput
{
	float4 clip : SV_Position;
	float3 direction : TEXCOORD0; // world-space view ray, interpolated
};

// One triangle that covers the screen, from the vertex index alone.
SkyOutput VSSky(uint vertexIndex : SV_VertexID)
{
	const float2 corner = float2((vertexIndex << 1) & 2, vertexIndex & 2);
	const float2 ndc = corner * 2.0 - 1.0;
	const float4 far = mul(g_Sky.inverseViewProjection, float4(ndc, 1.0, 1.0));
	const float4 near = mul(g_Sky.inverseViewProjection, float4(ndc, 0.0, 1.0));
	SkyOutput output;
	output.clip = float4(ndc, 1.0, 1.0);
	output.direction = far.xyz / far.w - near.xyz / near.w;

	return output;
}

float4 PSSky(SkyOutput input)
	: SV_Target0
{
	return ToDisplay(BackdropRadiance(input.direction));
}
