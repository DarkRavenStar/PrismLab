// Source/Render/Shaders/ForwardEnvironmentBindless.hlsl
// ForwardEnvironment.hlsl's image based lighting for the bindless model of the native Vulkan backend (ForwardBindless.hlsl).
//
// How it works:
//   - The surface is the material of BindlessCommon.hlsli, factors times textures.
//   - It is lit by the environment's spherical-harmonic irradiance.
//   - It is also lit by its prefiltered specular cube and the BRDF table (split sum).
//   - It is written as display values (exposure, filmic curve, sRGB).
//
// Pairing:
//   - Pairs with the vertex shaders of ForwardBindless.hlsl.
//   - The backdrop stays with PSSky of ForwardEnvironment.hlsl.
//
// Data:
//   - The environment's constants follow the frame constants in the frame buffer (BindlessTableLayout.hlsli).
//   - The heap indices of its two textures are in the push constants.
//   - Two variants like ForwardBindless.hlsl: *Heap and *Address.
//
// shader: PSEnvironmentBindlessHeap ps vulkan1.3
// shader: PSEnvironmentBindlessAddress ps vulkan1.3

#include "BindlessCommon.hlsli"
#include "SpecularAntiAliasing.hlsli"
#include "ToneMapping.hlsli"

// The cube views of the heap share the binding of the 2D views (BindlessCommon.hlsli g_Textures): a texture is read as the
// dimension it was created with.
[[vk::binding(0, 0)]] TextureCube<float4> g_Cubes[];

struct BindlessEnvironment
{
	float4 sh[BINDLESS_ENVIRONMENT_SH_COUNT]; // irradiance / pi, rgb in xyz (IBL.h BuildIBL)
	float4 parameters; // x exposure, y highest specular mip, z yaw
};

BindlessEnvironment LoadEnvironmentHeap()
{
	BindlessEnvironment environment;

	for (uint i = 0; i < BINDLESS_ENVIRONMENT_SH_COUNT; ++i)
	{
		environment.sh[i] = LoadHeap(g_Push.frameBuffer, BINDLESS_ENVIRONMENT_OFFSET + i * BINDLESS_MATRIX_ROW_BYTES);
	}

	environment.parameters = LoadHeap(g_Push.frameBuffer, BINDLESS_ENVIRONMENT_PARAMETERS_OFFSET);

	return environment;
}

BindlessEnvironment LoadEnvironmentAddress()
{
	BindlessEnvironment environment;

	for (uint i = 0; i < BINDLESS_ENVIRONMENT_SH_COUNT; ++i)
	{
		environment.sh[i] = LoadAddress(g_Push.frame, BINDLESS_ENVIRONMENT_OFFSET + i * BINDLESS_MATRIX_ROW_BYTES);
	}

	environment.parameters = LoadAddress(g_Push.frame, BINDLESS_ENVIRONMENT_PARAMETERS_OFFSET);

	return environment;
}

// The direction turned around +Y by the environment's yaw.
float3 EnvironmentDirection(BindlessEnvironment environment, float3 direction)
{
	const float sine = sin(environment.parameters.z);
	const float cosine = cos(environment.parameters.z);

	return float3(cosine * direction.x - sine * direction.z, direction.y, sine * direction.x + cosine * direction.z);
}

// Irradiance / pi from nine spherical-harmonic coefficients (the same basis constants as PBRLighting.hlsli IrradianceFromSh).
float3 IrradianceFromSh(BindlessEnvironment environment, float3 n)
{
	n = EnvironmentDirection(environment, n);
	float3 result = environment.sh[0].xyz * 0.282095;
	result += environment.sh[1].xyz * (0.488603 * n.y);
	result += environment.sh[2].xyz * (0.488603 * n.z);
	result += environment.sh[3].xyz * (0.488603 * n.x);
	result += environment.sh[4].xyz * (1.092548 * n.x * n.y);
	result += environment.sh[5].xyz * (1.092548 * n.y * n.z);
	result += environment.sh[6].xyz * (0.315392 * (3.0 * n.z * n.z - 1.0));
	result += environment.sh[7].xyz * (1.092548 * n.x * n.z);
	result += environment.sh[8].xyz * (0.546274 * (n.x * n.x - n.y * n.y));

	return max(result, 0.0);
}

float4 ShadeBindlessEnvironment(VertexOutput input, BindlessMaterial material, BindlessEnvironment environment, float3 camera)
{
	const BindlessSurface surface = EvaluateBindlessSurface(input, material);
	const float3 view = normalize(camera - input.worldPosition);
	const float normalDotView = max(dot(surface.normal, view), 1e-4);
	const float roughness = FilteredRoughness(clamp(surface.roughness, MIN_ROUGHNESS, 1.0), surface.normal);
	const float metallic = saturate(surface.metallic);
	const float3 f0 = lerp(float3(DIELECTRIC_F0, DIELECTRIC_F0, DIELECTRIC_F0), surface.baseColor, metallic);
	const float3 diffuseColor = surface.baseColor * (1.0 - metallic);
	const float3 reflection = reflect(-view, surface.normal);
	const float3 prefiltered = g_Cubes[g_Push.specularCube]
								   .SampleLevel
								   (
									   g_Samplers[g_Push.specularCube],
									   EnvironmentDirection(environment, reflection),
									   roughness * environment.parameters.y
								   )
								   .rgb;
	const float2 brdf =
		g_Textures[g_Push.brdfTable]
		.SampleLevel(g_Samplers[g_Push.brdfTable], float2(roughness, normalDotView), 0)
		.rg;
	// split sum: grazing reflectance (f90) is 1
	const float3 specular = prefiltered * (f0 * brdf.x + brdf.y);
	// What the dielectric part reflects does not reach its diffuse layer (PBRLighting.hlsli UnreflectedShare, one grey F0 here).
	const float unreflectedShare = saturate(1.0 - (DIELECTRIC_F0 * brdf.x + brdf.y));
	const float3 diffuse = diffuseColor * IrradianceFromSh(environment, surface.normal) * unreflectedShare;
	const float3 radiance = (diffuse + specular) * surface.occlusion + surface.emissive;

	return float4(EncodeSrgb(ToneMap(radiance * environment.parameters.x)), 1.0);
}

float4 PSEnvironmentBindlessHeap(VertexOutput input)
	: SV_Target0
{
	return ShadeBindlessEnvironment
	(
		input,
		LoadMaterialHeap(input.material),
		LoadEnvironmentHeap(),
		LoadHeap(g_Push.frameBuffer, BINDLESS_FRAME_CAMERA_POSITION_OFFSET).xyz
	);
}

float4 PSEnvironmentBindlessAddress(VertexOutput input)
	: SV_Target0
{
	return ShadeBindlessEnvironment
	(
		input,
		LoadMaterialAddress(input.material),
		LoadEnvironmentAddress(),
		LoadAddress(g_Push.frame, BINDLESS_FRAME_CAMERA_POSITION_OFFSET).xyz
	);
}
