// Source/Render/Shaders/PBRLighting.hlsli
// Image based lighting plus direct lights with one shadow-mapped directional light.
//
// Lights:
//   - Direct lights are directional, point and spot.
//   - They use GGX specular and Lambert diffuse.
//
// Who uses it:
//   - PBR.hlsl (glTF materials).
//   - The material-graph pixel shader that the model viewer builds at run time.
//   - ModelViewerGraphMaterial.cpp puts this file's text before the generated material HLSL, so it has no #include.
//
// Bindings and defines:
//   - Fragment resources, SDL GPU convention: constants set 3, samplers set 2.
//   - When slot 0 is taken by another constant buffer, a user of this file may set the constants' slot before including it.
//   - The defines for that are PRISMLAB_PBR_FRAME_REGISTER / PRISMLAB_PBR_FRAME_BINDING (default b0 / 0).
//   - With PRISMLAB_PBR_IBL_ONLY defined there are no direct lights and no shadow map.
//   - The specular cube and the BRDF table are then at t0 and t1.

static const float PI = 3.14159265;

// Precision:
//   - These stay float: positions, directions, depth, transforms, the GGX distribution and visibility.
//   - For GGX, alpha^2 of a smooth surface is below half precision's smallest normal number.
//   - Every radiance term stays float too: sunlight in lux passes half precision's 65504.
//
//   - Reflectances, colours of the material and Fresnel weights lie in [0, 1] and use min16float.
//   - That is half precision on GPUs that run it faster: Mali, Adreno, Apple.
//   - There it is SPIR-V RelaxedPrecision or DXIL minimum precision. It is float where the driver ignores the hint.
//
//   - Anything computed from a direction stays float too: normals, the tangent frame, their cosines.
//   - So does the Fresnel weight from a cosine.
//   - A half-precision cosine is off by up to 2^-11.
//   - That moves the weight (1 - cos)^5 by up to 5 x 2^-11 (about 0.0024) near grazing angles.
//   - That is along silhouettes and the slopes of a normal map. A bright environment scales that past one 8-bit step.
//
// Schlick's Fresnel between f0 (normal incidence) and f90 (grazing): the weight in float, the colours it blends in min16float.
min16float3 FresnelSchlick(min16float3 f0, min16float3 f90, float cosine)
{
	const float oneMinusCosine = 1.0 - cosine;
	const float squared = oneMinusCosine * oneMinusCosine;
	const min16float weight = (min16float)(squared * squared * oneMinusCosine);

	return f0 + (f90 - f0) * weight;
}

#ifndef PRISMLAB_PBR_FRAME_REGISTER
#define PRISMLAB_PBR_FRAME_REGISTER b0
#define PRISMLAB_PBR_FRAME_BINDING 0
#endif

// One light, the layout of ShaderLight in Lights.h (units: lux for directional, candela for point and spot lights).
struct PunctualLight
{
	float4 positionRange; // xyz position, w range (0 = unlimited)
	// xyz unit direction the light travels, w type: 0 directional, 1 point, 2 spot
	float4 directionType;
	float4 colorIntensity; // rgb colour x intensity
	// x, y: cone ramp saturate(cos * x + y)^2 (KHR_lights_punctual); z: 1 = this light uses the shadow map
	float4 spotScaleOffset;
};

#define PRISMLAB_MAX_LIGHTS 8

struct FrameConstantsFragment
{
	float4 cameraPosition;
	float4 sh[9]; // irradiance / pi, rgb in xyz (IBL.h BuildIBL)
	// x exposure (applied by the post pass, Post.hlsl), y highest specular mip, z environment yaw, w backdrop peak radiance (0 = none)
	float4 exposureAndSpecularMip;
	// world to the shadow map clip space (depth 0 near, 1 far)
	row_major float4x4 shadowViewProjection;
	// x depth bias (clip depth), y normal offset (world units), z 1 / resolution, w 1 = shadow map valid
	float4 shadowParameters;
	// x light count, y PCF radius in texels, z distance floor of the inverse-square term, w 1 = a graph material drawn on both
	// sides (ModelViewerGraphMaterial.cpp PSGraph; the model's own materials say it in their constants)
	float4 lightInfo;
	PunctualLight lights[PRISMLAB_MAX_LIGHTS];
};

[[vk::binding(PRISMLAB_PBR_FRAME_BINDING, 3)]] ConstantBuffer<FrameConstantsFragment> g_Frame
	: register(PRISMLAB_PBR_FRAME_REGISTER, space3);
#ifdef PRISMLAB_PBR_IBL_ONLY
[[vk::combinedImageSampler]] TextureCube<float4> g_Specular : register(t0, space2);

[[vk::combinedImageSampler]] SamplerState g_SpecularSampler : register(s0, space2);

[[vk::combinedImageSampler]] Texture2D g_BrdfLut : register(t1, space2);

[[vk::combinedImageSampler]] SamplerState g_BrdfLutSampler : register(s1, space2);
#else
[[vk::combinedImageSampler]] TextureCube<float4> g_Specular : register(t5, space2);

[[vk::combinedImageSampler]] SamplerState g_SpecularSampler : register(s5, space2);

[[vk::combinedImageSampler]] Texture2D g_BrdfLut : register(t6, space2);

[[vk::combinedImageSampler]] SamplerState g_BrdfLutSampler : register(s6, space2);

[[vk::combinedImageSampler]] Texture2D<float> g_ShadowMap : register(t7, space2);

// Nearest, clamped, less or equal (SamplerDesc::m_IsComparison).
[[vk::combinedImageSampler]] SamplerComparisonState g_ShadowMapSampler : register(s7, space2);
#endif

float3 IrradianceFromSh(float3 n)
{
	const float sine = sin(g_Frame.exposureAndSpecularMip.z);
	const float cosine = cos(g_Frame.exposureAndSpecularMip.z);
	n = float3(cosine * n.x - sine * n.z, n.y, sine * n.x + cosine * n.z);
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

float3 EnvironmentDirection(float3 direction)
{
	const float sine = sin(g_Frame.exposureAndSpecularMip.z);
	const float cosine = cos(g_Frame.exposureAndSpecularMip.z);

	return float3(cosine * direction.x - sine * direction.z, direction.y, sine * direction.x + cosine * direction.z);
}

// What a half float target can hold: above its range it stores infinity, which the tone curve turns into black.
float3 StorableRadiance(float3 color)
{
	const float highest = 60000.0;

	return min(max(color, 0.0), highest);
}

// The environment seen along a view ray. A peak above zero keeps a very bright part of the backdrop (a sunlit wall, the sun)
// from blowing out the frame: luminance above the peak is rolled off towards twice the peak. Surfaces are lit by the
// uncompressed environment.
float3 BackdropRadiance(float3 direction)
{
	float3 radiance = g_Specular.SampleLevel(g_SpecularSampler, EnvironmentDirection(normalize(direction)), 0).rgb;
	const float peak = g_Frame.exposureAndSpecularMip.w;

	if (peak > 0.0)
	{
		const float luminance = dot(radiance, float3(0.2126, 0.7152, 0.0722));

		if (luminance > peak)
		{
			const float excess = luminance - peak;
			radiance *= (peak + excess / (1.0 + excess / peak)) / luminance;
		}
	}

	return radiance;
}

#ifndef PRISMLAB_PBR_IBL_ONLY
// Fraction of the light that reaches worldPosition through the shadow map: the receiver is moved along its normal (more at
// grazing angles) and compared with a (2r+1)^2 box of texels, four texels per gather. 1 outside the map or when no shadow
// map is valid.
float ShadowVisibility(float3 worldPosition, float3 normal, float3 toLight)
{
	if (g_Frame.shadowParameters.w < 0.5)
	{
		return 1.0;
	}

	const float normalDotLight = saturate(dot(normal, toLight));
	const float3 offsetPosition = worldPosition + normal * (g_Frame.shadowParameters.y * (1.0 - normalDotLight));

	const float4 clip = mul(g_Frame.shadowViewProjection, float4(offsetPosition, 1.0));
	const float2 uv = clip.xy * float2(0.5, -0.5) + 0.5;
	const float receiverDepth = clip.z - g_Frame.shadowParameters.x;

	if (any(uv < 0.0) || any(uv > 1.0) || clip.z > 1.0)
	{
		return 1.0;
	}

	const int radius = (int)g_Frame.lightInfo.y;
	// The texel the receiver falls into, in whole texels: the box is centred on it.
	const float2 centerTexel = floor(uv / g_Frame.shadowParameters.z);
	float lit = 0.0;

	// A gather compares the four texels of a 2 x 2 block. radius + 1 blocks per axis cover one texel more than the box is
	// wide, so the last column and the last row of blocks count only their first texels: every texel of the box counts once.
	for (int y = -radius; y <= radius; y += 2)
	{
		const float hasSecondRow = y < radius ? 1.0 : 0.0;

		for (int x = -radius; x <= radius; x += 2)
		{
			const float hasSecondColumn = x < radius ? 1.0 : 0.0;
			// The corner the four texels share: half a texel from each of their centres, so rounding cannot pick others.
			const float2 corner = (centerTexel + float2(x, y) + 1.0) * g_Frame.shadowParameters.z;
			const float4 passed = g_ShadowMap.GatherCmpRed(g_ShadowMapSampler, corner, receiverDepth);

			// Gather order as (column, row) of the block: x (0, 1), y (1, 1), z (1, 0), w (0, 0).
			lit += dot(passed, float4(hasSecondRow, hasSecondColumn * hasSecondRow, hasSecondColumn, 1.0));
		}
	}

	const float texelCount = (float)((2 * radius + 1) * (2 * radius + 1));

	return lit / texelCount;
}
#endif

// Everything the lighting needs about one surface point. Reflectance of the dielectric part is given per channel (f0) and for
// grazing angles (f90) so KHR_materials_specular can tint and scale it; the clear coat (KHR_materials_clearcoat) is a second,
// glossy dielectric layer (index of refraction 1.5) over the whole base with its own roughness and normal.
struct PbrSurface
{
	float3 baseColor;
	float metallic;
	float roughness;
	float3 dielectricF0;
	float dielectricF90;
	float occlusion;
	float3 emissive;
	float clearcoat; // 0 = no coat layer
	float clearcoatRoughness;
	float3 clearcoatNormal;
	float3 sheenColor; // KHR_materials_sheen; black = no sheen layer
	float sheenRoughness;
};

static const float CLEARCOAT_F0 = 0.04; // index of refraction 1.5

// KHR_materials_sheen: a layer of fibres over the base (cloth, velvet), lit with the "Charlie" distribution and the visibility
// of Estevez and Kulla ("Production Friendly Microfacet Sheen BRDF", Sony Imageworks 2017), as the specification and the
// Khronos glTF sample viewer do. All of it is float (directions and their cosines, see the precision note at the top).
// The roughness is clamped to SHEEN_MIN_ROUGHNESS: below it the distribution is a spike that no sampling resolves.
static const float SHEEN_MIN_ROUGHNESS = 0.07;
static const uint SHEEN_ALBEDO_SIZE = 16;

// Directional albedo E(cos theta_v, r) of the sheen lobe (sheen colour 1): the share of the light the layer reflects. Rows:
// roughness 0..1, columns: cos theta_v 0..1, in equal steps. Generated by Tools/SheenAlbedoTable.py (a numerical integral
// of the lobe below), which also checks this copy (--check).
static const float SHEEN_ALBEDO[256] =
{
	1.0000, 0.6944, 0.2186, 0.0561, 0.0124, 0.0022, 0.0003, 0.0000,
	0.0000, 0.0000, 0.0000, 0.0000, 0.0000, 0.0000, 0.0000, 0.0000, // r = 0.000
	1.0000, 0.6944, 0.2186, 0.0561, 0.0124, 0.0022, 0.0003, 0.0000,
	0.0000, 0.0000, 0.0000, 0.0000, 0.0000, 0.0000, 0.0000, 0.0000, // r = 0.067
	1.0000, 0.7469, 0.4002, 0.2061, 0.1038, 0.0502, 0.0229, 0.0097,
	0.0038, 0.0013, 0.0004, 0.0001, 0.0000, 0.0000, 0.0000, 0.0000, // r = 0.133
	0.9175, 0.6852, 0.4444, 0.2857, 0.1837, 0.1166, 0.0724, 0.0436,
	0.0252, 0.0139, 0.0071, 0.0033, 0.0014, 0.0004, 0.0001, 0.0000, // r = 0.200
	0.7768, 0.6365, 0.4557, 0.3260, 0.2347, 0.1684, 0.1195, 0.0833,
	0.0568, 0.0378, 0.0242, 0.0147, 0.0082, 0.0040, 0.0016, 0.0003, // r = 0.267
	0.6986, 0.6091, 0.4640, 0.3540, 0.2721, 0.2093, 0.1600, 0.1211,
	0.0903, 0.0663, 0.0476, 0.0330, 0.0217, 0.0131, 0.0068, 0.0024, // r = 0.333
	0.6568, 0.5989, 0.4763, 0.3794, 0.3043, 0.2447, 0.1963, 0.1562,
	0.1232, 0.0963, 0.0742, 0.0558, 0.0404, 0.0276, 0.0171, 0.0086, // r = 0.400
	0.6382, 0.6017, 0.4939, 0.4060, 0.3354, 0.2781, 0.2303, 0.1898,
	0.1553, 0.1265, 0.1021, 0.0810, 0.0625, 0.0463, 0.0321, 0.0197, // r = 0.467
	0.6353, 0.6137, 0.5161, 0.4345, 0.3667, 0.3107, 0.2632, 0.2222,
	0.1867, 0.1566, 0.1305, 0.1074, 0.0867, 0.0679, 0.0508, 0.0353, // r = 0.533
	0.6431, 0.6320, 0.5414, 0.4643, 0.3983, 0.3428, 0.2952, 0.2537,
	0.2172, 0.1860, 0.1587, 0.1342, 0.1118, 0.0911, 0.0719, 0.0540, // r = 0.600
	0.6576, 0.6534, 0.5678, 0.4940, 0.4295, 0.3739, 0.3259, 0.2837,
	0.2463, 0.2142, 0.1859, 0.1603, 0.1367, 0.1147, 0.0941, 0.0746, // r = 0.667
	0.6752, 0.6751, 0.5931, 0.5219, 0.4587, 0.4029, 0.3543, 0.3114,
	0.2732, 0.2404, 0.2113, 0.1849, 0.1605, 0.1376, 0.1161, 0.0957, // r = 0.733
	0.6922, 0.6942, 0.6150, 0.5459, 0.4839, 0.4283, 0.3792, 0.3357,
	0.2970, 0.2637, 0.2341, 0.2072, 0.1823, 0.1589, 0.1368, 0.1160, // r = 0.800
	0.7047, 0.7076, 0.6309, 0.5639, 0.5033, 0.4483, 0.3991, 0.3555,
	0.3166, 0.2830, 0.2533, 0.2263, 0.2012, 0.1777, 0.1555, 0.1346, // r = 0.867
	0.7088, 0.7126, 0.6384, 0.5736, 0.5147, 0.4610, 0.4125, 0.3693,
	0.3307, 0.2975, 0.2681, 0.2414, 0.2166, 0.1934, 0.1714, 0.1508, // r = 0.933
	0.7007, 0.7061, 0.6349, 0.5728, 0.5163, 0.4645, 0.4176, 0.3757,
	0.3382, 0.3060, 0.2775, 0.2516, 0.2276, 0.2051, 0.1838, 0.1638, // r = 1.000
};

// E(cos theta_v, r) interpolated bilinearly from SHEEN_ALBEDO.
float SheenAlbedo(float normalDotView, float roughness)
{
	const float2 position = saturate(float2(normalDotView, roughness)) * (float)(SHEEN_ALBEDO_SIZE - 1);

	const uint2 low = min((uint2)position, SHEEN_ALBEDO_SIZE - 2);
	const float2 blend = position - (float2)low;
	const uint row = low.y * SHEEN_ALBEDO_SIZE + low.x;
	const float top = lerp(SHEEN_ALBEDO[row], SHEEN_ALBEDO[row + 1], blend.x);
	const float bottom = lerp(SHEEN_ALBEDO[row + SHEEN_ALBEDO_SIZE], SHEEN_ALBEDO[row + SHEEN_ALBEDO_SIZE + 1], blend.x);

	return lerp(top, bottom, blend.y);
}

// The "Charlie" distribution: (2 + 1 / alpha) sin(theta_h)^(1 / alpha) / (2 pi), alpha = roughness^2.
float SheenDistribution(float roughness, float normalDotHalf)
{
	const float alpha = roughness * roughness;
	const float sineSquared = max(1.0 - normalDotHalf * normalDotHalf, 0.0);

	return (2.0 + 1.0 / alpha) * pow(sineSquared, 0.5 / alpha) / (2.0 * PI);
}

// Estevez and Kulla's fit of the shadowing term Lambda (interpolated between their alpha = 0 and alpha = 1 coefficients).
float SheenLambdaFit(float x, float alpha)
{
	const float t = (1.0 - alpha) * (1.0 - alpha);
	const float a = lerp(21.5473, 25.3245, t);
	const float b = lerp(3.82987, 3.32435, t);
	const float c = lerp(0.19823, 0.16801, t);
	const float d = lerp(-1.97760, -1.27393, t);
	const float e = lerp(-4.32054, -4.85967, t);

	return a / (1.0 + b * pow(x, c)) + d * x + e;
}

float SheenLambda(float cosine, float alpha)
{
	return cosine < 0.5
		? exp(SheenLambdaFit(cosine, alpha))
		: exp(2.0 * SheenLambdaFit(0.5, alpha) - SheenLambdaFit(1.0 - cosine, alpha));
}

float SheenVisibility(float normalDotLight, float normalDotView, float roughness)
{
	const float alpha = roughness * roughness;
	const float lambdas = 1.0 + SheenLambda(normalDotView, alpha) + SheenLambda(normalDotLight, alpha);

	return saturate(1.0 / (lambdas * (4.0 * normalDotView * normalDotLight)));
}

bool HasSheen(PbrSurface surface)
{
	return max(surface.sheenColor.r, max(surface.sheenColor.g, surface.sheenColor.b)) > 0.0;
}

// The share of the light the sheen layer passes to and from the layers below it (albedo scaling).
float SheenPassedShare(PbrSurface surface, float sheenAlbedo)
{
	const float sheenMax = max(surface.sheenColor.r, max(surface.sheenColor.g, surface.sheenColor.b));

	return saturate(1.0 - sheenMax * sheenAlbedo);
}

// GGX distribution, height-correlated Smith visibility, Schlick Fresnel: the Cook-Torrance specular of one light.
float3 DirectSpecular
(
	float3 f0,
	float3 f90,
	float roughness,
	float normalDotView,
	float normalDotLight,
	float normalDotHalf,
	float viewDotHalf
)
{
	const float alpha = roughness * roughness;
	const float alphaSquared = alpha * alpha;
	const float denominator = normalDotHalf * normalDotHalf * (alphaSquared - 1.0) + 1.0;
	const float distribution = alphaSquared / (PI * denominator * denominator);
	const float visibilityView = normalDotLight * sqrt(normalDotView * normalDotView * (1.0 - alphaSquared) + alphaSquared);

	const float visibilityLight = normalDotView * sqrt(normalDotLight * normalDotLight * (1.0 - alphaSquared) + alphaSquared);

	const float visibility = 0.5 / max(visibilityView + visibilityLight, 1e-5);
	const min16float3 fresnel = FresnelSchlick((min16float3)f0, (min16float3)f90, viewDotHalf);

	return (distribution * visibility) * (float3)fresnel;
}

// What the specular layer of a dielectric lets through to the diffuse one: 1 minus the largest channel it reflects
// (KHR_materials_specular: "The base is weighted with 1 - weight * max_value(fresnel(ior, f0_color))").
float UnreflectedShare(float3 reflected)
{
	return saturate(1.0 - max(reflected.r, max(reflected.g, reflected.b)));
}

struct DirectLighting
{
	float3 base; // light reaching the base layer (diffuse + specular)
	float3 coat; // specular of the clear coat layer, already weighted by its factor
	// the sheen layer's own reflection (KHR_materials_sheen), not yet scaled by the coat
	float3 sheen;
};

#ifdef PRISMLAB_PBR_IBL_ONLY
DirectLighting ShadeDirectLights
(
	PbrSurface surface,
	float3 diffuseColor,
	float3 f0,
	float3 f90,
	float3 worldPosition,
	float3 normal,
	float3 view
)
{
	DirectLighting result;
	result.base = float3(0.0, 0.0, 0.0);
	result.coat = float3(0.0, 0.0, 0.0);
	result.sheen = float3(0.0, 0.0, 0.0);

	return result;
}
#else
// Radiance the direct lights add at one point: Lambert diffuse (the same diffuse as the image based term: albedo / pi times the
// irradiance) plus the GGX specular, per light, with the range window, the spot cone and the shadow of the shadow-casting light.
// The clear coat layer gets its own specular lobe from its own normal.
DirectLighting ShadeDirectLights
(
	PbrSurface surface,
	float3 diffuseColor,
	float3 f0,
	float3 f90,
	float3 worldPosition,
	float3 normal,
	float3 view
)
{
	const float normalDotView = max(dot(normal, view), 1e-4);
	const float coatNormalDotView = max(dot(surface.clearcoatNormal, view), 1e-4);
	const bool hasSheen = HasSheen(surface);
	const float sheenRoughness = max(surface.sheenRoughness, SHEEN_MIN_ROUGHNESS);
	DirectLighting result;
	result.base = float3(0.0, 0.0, 0.0);
	result.coat = float3(0.0, 0.0, 0.0);
	result.sheen = float3(0.0, 0.0, 0.0);
	const uint lightCount = min((uint)g_Frame.lightInfo.x, (uint)PRISMLAB_MAX_LIGHTS);

	for (uint i = 0; i < lightCount; ++i)
	{
		const PunctualLight light = g_Frame.lights[i];
		const uint type = (uint)(light.directionType.w + 0.5);
		float3 toLight;
		float attenuation = 1.0;

		if (type == 0)
		{
			toLight = -light.directionType.xyz;
		}
		else
		{
			const float3 offset = light.positionRange.xyz - worldPosition;
			const float offsetLength = length(offset);
			const float distance = max(offsetLength, g_Frame.lightInfo.z);
			toLight = offsetLength > 0.0 ? offset / offsetLength : float3(0.0, 0.0, 0.0);
			attenuation = 1.0 / (distance * distance);

			if (light.positionRange.w > 0.0)
			{
				const float ratio = distance / light.positionRange.w;
				attenuation *= saturate(1.0 - ratio * ratio * ratio * ratio);
			}

			if (type == 2)
			{
				const float cone =
					saturate(dot(-toLight, light.directionType.xyz) * light.spotScaleOffset.x +
						light.spotScaleOffset.y);

				attenuation *= cone * cone;
			}
		}

		const float normalDotLight = saturate(dot(normal, toLight));
		const float coatNormalDotLight = surface.clearcoat > 0.0 ? saturate(dot(surface.clearcoatNormal, toLight)) : 0.0;

		if ((normalDotLight <= 0.0 && coatNormalDotLight <= 0.0) || attenuation <= 0.0)
		{
			continue;
		}

		float visibility = 1.0;

		if (light.spotScaleOffset.z > 0.5)
		{
			visibility = ShadowVisibility(worldPosition, normal, toLight);
		}

		// a view exactly opposite the light sums to zero: the length is floored so the half vector stays finite
		const float3 viewPlusLight = view + toLight;
		const float3 halfVector = viewPlusLight * rsqrt(max(dot(viewPlusLight, viewPlusLight), 1e-8));
		const float viewDotHalf = saturate(dot(view, halfVector));
		const float3 lightColor = light.colorIntensity.rgb * (attenuation * visibility);

		if (normalDotLight > 0.0)
		{
			const float normalDotHalf = saturate(dot(normal, halfVector));
			const float3 specular =
				DirectSpecular(f0, f90, surface.roughness, normalDotView, normalDotLight, normalDotHalf, viewDotHalf);

			const float3 reflected =
				(float3)FresnelSchlick((min16float3)surface.dielectricF0, (min16float3)surface.dielectricF90, viewDotHalf);

			result.base += (diffuseColor * (UnreflectedShare(reflected) / PI) + specular) * lightColor * normalDotLight;

			if (hasSheen)
			{
				const float sheen = SheenDistribution(sheenRoughness, normalDotHalf) *
					SheenVisibility(normalDotLight, normalDotView, sheenRoughness);

				result.sheen += surface.sheenColor * (sheen * normalDotLight) * lightColor;
			}
		}

		if (coatNormalDotLight > 0.0)
		{
			const float coatNormalDotHalf = saturate(dot(surface.clearcoatNormal, halfVector));
			const float3 coatSpecular = DirectSpecular
			(
				float3(CLEARCOAT_F0, CLEARCOAT_F0, CLEARCOAT_F0),
				float3(1.0, 1.0, 1.0),
				surface.clearcoatRoughness,
				coatNormalDotView,
				coatNormalDotLight,
				coatNormalDotHalf,
				viewDotHalf
			);

			result.coat += coatSpecular * lightColor * (coatNormalDotLight * surface.clearcoat);
		}
	}

	return result;
}
#endif

// The share of the light the clear coat passes to and from the layers below it.
float CoatPassedShare(PbrSurface surface, float coatNormalDotView)
{
	const float coatFresnel = (float)FresnelSchlick((min16float3)CLEARCOAT_F0, (min16float3)1.0, saturate(coatNormalDotView)).x;

	return 1.0 - surface.clearcoat * coatFresnel;
}

// Lighting of one surface point: diffuse from the SH irradiance, specular from the prefiltered cube and the BRDF table
// (split sum), times occlusion, plus the direct lights (the occlusion map does not dim them) and emission. The clear coat, when
// present, adds its own specular and dims everything below it by (1 - coat weight x coat Fresnel). Returns linear radiance
// before exposure.
float3 ShadePbrSurfaceWeighted(PbrSurface surface, float3 worldPosition, float3 normal, float3 view, float diffuseWeight)
{
	const float normalDotView = max(dot(normal, view), 1e-4);
	const min16float metallic = (min16float)surface.metallic;
	const min16float3 baseColor = (min16float3)surface.baseColor;
	const min16float3 f0Half = lerp((min16float3)surface.dielectricF0, baseColor, metallic);
	const min16float3 f90Half = lerp((min16float3)surface.dielectricF90, (min16float3)1.0, metallic);

	const min16float3 diffuseHalf = baseColor * (((min16float)1.0 - metallic) * (min16float)diffuseWeight);

	const float3 f0 = (float3)f0Half;
	const float3 f90 = (float3)f90Half;
	const float3 diffuseColor = (float3)diffuseHalf;
	const float3 irradiance = IrradianceFromSh(normal);
	const float3 reflection = reflect(-view, normal);
	const float3 prefiltered = g_Specular
								   .SampleLevel
								   (
									   g_SpecularSampler,
									   EnvironmentDirection(reflection),
									   surface.roughness * g_Frame.exposureAndSpecularMip.y
								   )
								   .rgb;
	// The split-sum scale and bias are in [0, 1]: the weight of the prefiltered radiance is computed in half precision.
	const min16float2 brdf =
		(min16float2)g_BrdfLut.SampleLevel(g_BrdfLutSampler, float2(surface.roughness, normalDotView), 0).rg;
	const float3 specular = prefiltered * (float3)(f0Half * brdf.x + f90Half * brdf.y);
	const DirectLighting direct = ShadeDirectLights(surface, diffuseColor, f0, f90, worldPosition, normal, view);

	const float3 dielectricReflected = surface.dielectricF0 * brdf.x + surface.dielectricF90 * brdf.y;
	const float3 diffuse = diffuseColor * irradiance * UnreflectedShare(dielectricReflected);
	const float3 reflectedBase = (diffuse + specular) * surface.occlusion + direct.base;
	float3 baseLayer = reflectedBase + surface.emissive;

	if (HasSheen(surface))
	{
		// The sheen layer reflects E (its directional albedo) of the light and passes the rest to the layers below (albedo
		// scaling, energy conservation). Its image based part is the environment along the reflection, blurred to the sheen
		// roughness, times the sheen colour and E.
		const float sheenRoughness = max(surface.sheenRoughness, SHEEN_MIN_ROUGHNESS);
		const float sheenAlbedo = SheenAlbedo(normalDotView, sheenRoughness);
		const float3 sheenPrefiltered = g_Specular
											.SampleLevel
											(
												g_SpecularSampler,
												EnvironmentDirection(reflection),
												sheenRoughness * g_Frame.exposureAndSpecularMip.y
											)
											.rgb;
		const float3 sheenLight = sheenPrefiltered * surface.sheenColor * (sheenAlbedo * surface.occlusion) +
			direct.sheen;

		baseLayer = reflectedBase * SheenPassedShare(surface, sheenAlbedo) + sheenLight + surface.emissive;
	}

	if (surface.clearcoat <= 0.0)
	{
		return baseLayer;
	}

	const float coatNormalDotView = max(dot(surface.clearcoatNormal, view), 1e-4);
	const float3 coatReflection = reflect(-view, surface.clearcoatNormal);
	const float3 coatPrefiltered = g_Specular
									   .SampleLevel
									   (
										   g_SpecularSampler,
										   EnvironmentDirection(coatReflection),
										   surface.clearcoatRoughness * g_Frame.exposureAndSpecularMip.y
									   )
									   .rgb;
	const float2 coatBrdf =
		g_BrdfLut
		.SampleLevel(g_BrdfLutSampler, float2(surface.clearcoatRoughness, coatNormalDotView), 0)
		.rg;
	const float3 coatSpecular =
		coatPrefiltered * (CLEARCOAT_F0 * coatBrdf.x + coatBrdf.y) * (surface.clearcoat * surface.occlusion);

	return baseLayer * CoatPassedShare(surface, coatNormalDotView) + coatSpecular + direct.coat;
}

// The share of the light from below the surface (KHR_materials_transmission) that its sheen and its clear coat pass on.
float LayersPassedShare(PbrSurface surface, float3 normal, float3 view)
{
	float share = 1.0;

	if (HasSheen(surface))
	{
		const float normalDotView = max(dot(normal, view), 1e-4);
		share = SheenPassedShare(surface, SheenAlbedo(normalDotView, max(surface.sheenRoughness, SHEEN_MIN_ROUGHNESS)));
	}

	return share * CoatPassedShare(surface, max(dot(surface.clearcoatNormal, view), 1e-4));
}

// ShadePbrSurfaceWeighted with all of the diffuse light. For KHR_materials_transmission the caller uses the weighted function
// with diffuseWeight = 1 - transmission and adds the light that passes through.
float3 ShadePbrSurface(PbrSurface surface, float3 worldPosition, float3 normal, float3 view)
{
	return ShadePbrSurfaceWeighted(surface, worldPosition, normal, view, 1.0);
}

// The metallic-roughness model without extensions, for callers that have a scalar reflectance (glTF default 0.04; the material
// graph derives it from the index of refraction).
float3 ShadePbr
(
	float3 baseColor,
	float metallic,
	float roughness,
	float f0Dielectric,
	float3 worldPosition,
	float3 normal,
	float3 view,
	float occlusion,
	float3 emissive
)
{
	PbrSurface surface;
	surface.baseColor = baseColor;
	surface.metallic = metallic;
	surface.roughness = roughness;
	surface.dielectricF0 = float3(f0Dielectric, f0Dielectric, f0Dielectric);
	surface.dielectricF90 = 1.0;
	surface.occlusion = occlusion;
	surface.emissive = emissive;
	surface.clearcoat = 0.0;
	surface.clearcoatRoughness = 0.0;
	surface.clearcoatNormal = normal;
	surface.sheenColor = float3(0.0, 0.0, 0.0);
	surface.sheenRoughness = 0.0;

	return ShadePbrSurface(surface, worldPosition, normal, view);
}
