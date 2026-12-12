// Source/Render/Shaders/PbrLighting.hlsli
// Image based lighting plus direct lights (directional, point, spot; GGX specular and Lambert diffuse) with one shadow-mapped
// directional light, shared by Pbr.hlsl (glTF materials) and the material-graph pixel shader that the model viewer builds at
// run time (ModelViewer.cpp prepends this file's text to the generated material HLSL, so it must stay free of #include).
// Fragment resources, SDL GPU convention: constants set 3, samplers set 2. A user of this file may define PRISMLAB_PBR_FRAME_REGISTER /
// PRISMLAB_PBR_FRAME_BINDING (default b0 / 0) before including it, when slot 0 is taken by another constant buffer. With
// PRISMLAB_PBR_IBL_ONLY defined there are no direct lights and no shadow map, and the specular cube and the BRDF table
// are at t0 and t1.

static const float PI = 3.14159265;

// Precision: positions, directions, depth, transforms, the GGX distribution and visibility (alpha^2 of a smooth surface is below
// half precision's smallest normal number) and every radiance term (sunlight in lux passes half precision's 65504) stay float.
// Reflectances, colours of the material and Fresnel weights lie in [0, 1] and use min16float: half precision on GPUs that run it
// faster (Mali, Adreno, Apple: SPIR-V RelaxedPrecision, DXIL minimum precision), float where the driver ignores the hint.
// Schlick's Fresnel between f0 (normal incidence) and f90 (grazing).
min16float3 FresnelSchlick(min16float3 f0, min16float3 f90, min16float cosine)
{
	const min16float oneMinusCosine = (min16float)1.0 - cosine;
	const min16float squared = oneMinusCosine * oneMinusCosine;

	return f0 + (f90 - f0) * (squared * squared * oneMinusCosine);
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
	float4 lightInfo; // x light count, y PCF radius in texels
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

	return float3
	(
		cosine * direction.x - sine * direction.z,
		direction.y,
		sine * direction.x + cosine * direction.z
	);
}

// The environment seen along a view ray. A peak above zero keeps a very bright part of the backdrop (a sunlit wall, the sun)
// from blowing out the frame: luminance above the peak is rolled off towards twice the peak. Surfaces are lit by the
// uncompressed environment.
float3 BackdropRadiance(float3 direction)
{
	float3 radiance =
		g_Specular.SampleLevel(g_SpecularSampler, EnvironmentDirection(normalize(direction)), 0)
			.rgb;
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
	const float3 offsetPosition =
		worldPosition + normal * (g_Frame.shadowParameters.y * (1.0 - normalDotLight));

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
			const float4 passed =
				g_ShadowMap.GatherCmpRed(g_ShadowMapSampler, corner, receiverDepth);

			// Gather order as (column, row) of the block: x (0, 1), y (1, 1), z (1, 0), w (0, 0).
			lit +=
				dot(passed,
					float4(hasSecondRow, hasSecondColumn * hasSecondRow, hasSecondColumn, 1.0));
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
};

static const float CLEARCOAT_F0 = 0.04; // index of refraction 1.5

// GGX distribution, height-correlated Smith visibility, Schlick Fresnel: the Cook-Torrance specular of one light.
float3 DirectSpecular(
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
	const float visibilityView =
		normalDotLight * sqrt(normalDotView * normalDotView * (1.0 - alphaSquared) + alphaSquared);

	const float visibilityLight =
		normalDotView * sqrt(normalDotLight * normalDotLight * (1.0 - alphaSquared) + alphaSquared);

	const float visibility = 0.5 / max(visibilityView + visibilityLight, 1e-5);
	const min16float3 fresnel =
		FresnelSchlick((min16float3)f0, (min16float3)f90, (min16float)viewDotHalf);

	return (distribution * visibility) * (float3)fresnel;
}

struct DirectLighting
{
	float3 base; // light reaching the base layer (diffuse + specular)
	float3 coat; // specular of the clear coat layer, already weighted by its factor
};

#ifdef PRISMLAB_PBR_IBL_ONLY
DirectLighting ShadeDirectLights(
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

	return result;
}
#else
// Radiance the direct lights add at one point: Lambert diffuse (the same diffuse as the image based term: albedo / pi times the
// irradiance) plus the GGX specular, per light, with the range window, the spot cone and the shadow of the shadow-casting light.
// The clear coat layer gets its own specular lobe from its own normal.
DirectLighting ShadeDirectLights(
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
	DirectLighting result;
	result.base = float3(0.0, 0.0, 0.0);
	result.coat = float3(0.0, 0.0, 0.0);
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
			const float distance = max(length(offset), 0.01);
			toLight = offset / distance;
			attenuation = 1.0 / (distance * distance);

			if (light.positionRange.w > 0.0)
			{
				const float ratio = distance / light.positionRange.w;
				const float window = saturate(1.0 - ratio * ratio * ratio * ratio);
				attenuation *= window * window;
			}

			if (type == 2)
			{
				const float cone = saturate
				(
					dot(-toLight, light.directionType.xyz) * light.spotScaleOffset.x +
					light.spotScaleOffset.y
				);

				attenuation *= cone * cone;
			}
		}

		const float normalDotLight = saturate(dot(normal, toLight));
		const float coatNormalDotLight =
			surface.clearcoat > 0.0 ? saturate(dot(surface.clearcoatNormal, toLight)) : 0.0;

		if ((normalDotLight <= 0.0 && coatNormalDotLight <= 0.0) || attenuation <= 0.0)
		{
			continue;
		}

		float visibility = 1.0;

		if (light.spotScaleOffset.z > 0.5)
		{
			visibility = ShadowVisibility(worldPosition, normal, toLight);
		}

		const float3 halfVector = normalize(view + toLight);
		const float viewDotHalf = saturate(dot(view, halfVector));
		const float3 lightColor = light.colorIntensity.rgb * (attenuation * visibility);

		if (normalDotLight > 0.0)
		{
			const float normalDotHalf = saturate(dot(normal, halfVector));
			const float3 specular = DirectSpecular
			(
				f0,
				f90,
				surface.roughness,
				normalDotView,
				normalDotLight,
				normalDotHalf,
				viewDotHalf
			);

			result.base += (diffuseColor / PI + specular) * lightColor * normalDotLight;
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

// Lighting of one surface point: diffuse from the SH irradiance, specular from the prefiltered cube and the BRDF table
// (split sum), times occlusion, plus the direct lights (the occlusion map does not dim them) and emission. The clear coat, when
// present, adds its own specular and dims everything below it by (1 - coat weight x coat Fresnel). Returns linear radiance
// before exposure.
float3 ShadePbrSurfaceWeighted(
	PbrSurface surface,
	float3 worldPosition,
	float3 normal,
	float3 view,
	float diffuseWeight
)
{
	const float normalDotView = max(dot(normal, view), 1e-4);
	const min16float metallic = (min16float)surface.metallic;
	const min16float3 baseColor = (min16float3)surface.baseColor;
	const min16float3 f0Half = lerp((min16float3)surface.dielectricF0, baseColor, metallic);
	const min16float3 f90Half =
		lerp((min16float3)surface.dielectricF90, (min16float3)1.0, metallic);

	const min16float3 diffuseHalf =
		baseColor * (((min16float)1.0 - metallic) * (min16float)diffuseWeight);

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
	const min16float2 brdf = (min16float2
	)g_BrdfLut.SampleLevel(g_BrdfLutSampler, float2(surface.roughness, normalDotView), 0)
								 .rg;
	const float3 specular = prefiltered * (float3)(f0Half * brdf.x + f90Half * brdf.y);
	const DirectLighting direct =
		ShadeDirectLights(surface, diffuseColor, f0, f90, worldPosition, normal, view);

	const float3 baseLayer =
		(diffuseColor * irradiance + specular) * surface.occlusion + direct.base + surface.emissive;

	if (surface.clearcoat <= 0.0)
	{
		return baseLayer;
	}

	const float coatNormalDotView = max(dot(surface.clearcoatNormal, view), 1e-4);
	const float3 coatReflection = reflect(-view, surface.clearcoatNormal);
	const float3 coatPrefiltered =
		g_Specular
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
	const float3 coatSpecular = coatPrefiltered * (CLEARCOAT_F0 * coatBrdf.x + coatBrdf.y) *
		(surface.clearcoat * surface.occlusion);

	const float coatFresnel = (float
	)FresnelSchlick((min16float3)CLEARCOAT_F0,
					(min16float3)1.0,
					(min16float)saturate(coatNormalDotView))
								  .x;

	return baseLayer * (1.0 - surface.clearcoat * coatFresnel) + coatSpecular + direct.coat;
}

// The surface with its diffuse light scaled: KHR_materials_transmission hands the share `transmission` of the dielectric's diffuse to
// the light that passes through, so the caller lights it with diffuseWeight = 1 - transmission and adds the transmitted light.
float3 ShadePbrSurface(PbrSurface surface, float3 worldPosition, float3 normal, float3 view)
{
	return ShadePbrSurfaceWeighted(surface, worldPosition, normal, view, 1.0);
}

// The metallic-roughness model without extensions, for callers that have a scalar reflectance (glTF default 0.04; the material
// graph derives it from the index of refraction).
float3 ShadePbr(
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

	return ShadePbrSurface(surface, worldPosition, normal, view);
}
