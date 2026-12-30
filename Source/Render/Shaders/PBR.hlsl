// Source/Render/Shaders/PBR.hlsl
// Metallic-roughness PBR with image based lighting, for the model viewer (ModelViewer.h).
//
// Inputs:
//   - glTF material textures.
//   - The environment as irradiance (9 spherical-harmonics coefficients).
//   - A GGX-prefiltered specular cube map and the split-sum BRDF table.
//
// Output:
//   - The passes write linear HDR light (RGBA16F or RG11B10F, ChooseViewerHDRFormat).
//   - Exposure, bloom, the filmic tone curve and the display encoding happen afterwards in Post.hlsl.
//
// Resource slots follow the SDL GPU convention:
//   - Vertex storage t/space0 (set 0), vertex uniforms b/space1 (set 1).
//   - Fragment samplers t/s space2 (set 2), fragment uniforms b/space3 (set 3).
//
// shader: VSModel vs
// shader: PSModel ps
// shader: PSModelMasked ps
// shader: PSModelTransmission ps
// shader: PSModelBehindGlass ps
// shader: PSGlassDepth ps
// shader: VSShadow vs
// shader: PSShadow ps
// shader: VSShadowMask vs
// shader: PSShadowMask ps
// shader: VSBackground vs
// shader: PSBackground ps

#include "PBRLighting.hlsli"

// Pushed once per pass: the camera, or in the shadow pass the light's view-projection (the inverse is the background's).
struct ViewConstantsVertex
{
	row_major float4x4 viewProjection;
	row_major float4x4 inverseViewProjection;
};

// One row of the instance buffer per draw of the model: the instance's transform. A draw call covers a batch of instances
// (ViewerDrawLists.h); each instance finds its row through the per-instance vertex stream (VertexInput.instanceIndex).
struct DrawConstantsVertex
{
	float4 worldRow0; // 3x4 world-from-local, translation in .w
	float4 worldRow1;
	float4 worldRow2;
	float4 normalRow0; // rows of the inverse transpose of the linear part
	float4 normalRow1;
	float4 normalRow2;
};

// Mirror of PBRMaterialConstants in PBRConstants.h (offsets pinned there by static_asserts).
#define PBR_TEXTURE_SLOT_COUNT 12

// Mirrors of the PBR_FEATURE_* bits of PBRConstants.h, read from dielectric.w. A material without a bit skips that part's
// texture samples and tangent frame.
static const uint PBR_FEATURE_NORMAL_MAP = 1;
static const uint PBR_FEATURE_SPECULAR = 2;
static const uint PBR_FEATURE_CLEARCOAT = 4;
static const uint PBR_FEATURE_CLEARCOAT_NORMAL = 8;
static const uint PBR_FEATURE_TRANSMISSION = 16;
static const uint PBR_FEATURE_SHEEN = 32;
static const uint PBR_FEATURE_SHEEN_COLOR_MAP = 64;
static const uint PBR_FEATURE_SHEEN_ROUGHNESS_MAP = 128;
static const uint PBR_FEATURE_TRANSMISSION_MAP = 256;
static const uint PBR_FEATURE_THICKNESS_MAP = 512;
static const uint PBR_FEATURE_DOUBLE_SIDED = 1024;
// Avoid division by a near-zero UV determinant when constructing the derivative tangent frame.
static const float TANGENT_DETERMINANT_EPSILON = 1e-12;
static const float MAPPED_NORMAL_EPSILON = 1e-12; // squared length below which a mapped normal has no direction

struct MaterialConstants
{
	float4 baseColor;
	// x metallic, y roughness, z normal scale, w occlusion strength
	float4 metallicRoughnessNormalOcclusion;
	// rgb emissive factor x strength, w alpha cutoff (negative = no alpha test)
	float4 emissiveCutoff;
	// x reflectance at normal incidence (from the IOR), y specular factor, z 1 = BLEND (write alpha), w feature bits (a uint)
	float4 dielectric;
	float4 specularColor; // rgb
	float4 clearcoat; // x factor, y roughness, z normal scale, w UV set bits (a uint)
	// x transmission factor, y thickness factor, z attenuation distance, w index of refraction
	float4 transmission;
	float4 attenuation; // rgb attenuation colour (KHR_materials_volume)
	float4 sheen; // rgb sheen colour, w sheen roughness (KHR_materials_sheen)
	float4 uvMatrix[PBR_TEXTURE_SLOT_COUNT]; // per slot: (m0, m1, m3, m4)
	float4 uvTranslation[(PBR_TEXTURE_SLOT_COUNT + 1) / 2]; // two (tx, ty) pairs per float4
};

[[vk::binding(0, 0)]] StructuredBuffer<DrawConstantsVertex> g_Instances : register(t0, space0);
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
// t5..t7 belong to the environment (PBRLighting.hlsli); the extension textures follow.
[[vk::combinedImageSampler]] Texture2D g_SpecularStrength : register(t8, space2);
[[vk::combinedImageSampler]] SamplerState g_SpecularStrengthSampler : register(s8, space2);
[[vk::combinedImageSampler]] Texture2D g_SpecularColor : register(t9, space2);
[[vk::combinedImageSampler]] SamplerState g_SpecularColorSampler : register(s9, space2);
[[vk::combinedImageSampler]] Texture2D g_Clearcoat : register(t10, space2);
[[vk::combinedImageSampler]] SamplerState g_ClearcoatSampler : register(s10, space2);
[[vk::combinedImageSampler]] Texture2D g_ClearcoatRoughness : register(t11, space2);
[[vk::combinedImageSampler]] SamplerState g_ClearcoatRoughnessSampler : register(s11, space2);
[[vk::combinedImageSampler]] Texture2D g_ClearcoatNormal : register(t12, space2);
[[vk::combinedImageSampler]] SamplerState g_ClearcoatNormalSampler : register(s12, space2);
// KHR_materials_transmission in red, KHR_materials_volume thickness in green: one image (the importer packs two into one), so
// the transmission pass keeps t15 for its scene colour within SDL GPU's 16 samplers per stage.
[[vk::combinedImageSampler]] Texture2D g_Transmission : register(t13, space2);
[[vk::combinedImageSampler]] SamplerState g_TransmissionSampler : register(s13, space2);
// KHR_materials_sheen: rgb colour, alpha roughness. Read by both pixel shaders.
[[vk::combinedImageSampler]] Texture2D g_Sheen : register(t14, space2);
[[vk::combinedImageSampler]] SamplerState g_SheenSampler : register(s14, space2);

// The transmission pass only (PSModelTransmission): the opaque scene as one atlas of blurred levels, and what turns a world position
// into a pixel of it. Mirror of TransmissionConstants in ModelViewerParts.h. Level rectangles: SceneColorAtlas.h.
struct TransmissionConstants
{
	row_major float4x4 viewProjection;
	float4 picture; // x width, y height of the opaque scene (level 0), z number of levels, w unused
};

[[vk::binding(2, 3)]] ConstantBuffer<TransmissionConstants> g_Transmission_Constants : register(b2, space3);
// PSModelBehindGlass reads the depth of the nearest glass here instead.
[[vk::combinedImageSampler]] Texture2D g_SceneColor : register(t15, space2);
[[vk::combinedImageSampler]] SamplerState g_SceneColorSampler : register(s15, space2);

// Mirror of PackedVertex in PackedVertex.h.
struct VertexInput
{
	float3 position : TEXCOORD0;
	float2 normal : TEXCOORD1; // octahedral
	float2 uv : TEXCOORD2;
	float2 uv1 : TEXCOORD3; // zero when the model has no TEXCOORD_1
	float2 tangent : TEXCOORD4; // octahedral, with the bitangent sign; read it with DecodeTangent
	// Row of g_Instances, from the per-instance vertex stream (slot 1). A vertex attribute rather than SV_InstanceID: the
	// stream is read at firstInstance + instance on both Direct3D 12 and Vulkan, where SV_InstanceID would start at 0 on one
	// and at firstInstance on the other.
	uint instanceIndex : TEXCOORD5;
};

// Mirror of PACKED_NO_TANGENT in PackedVertex.h: both values of the tangent code of a vertex without a tangent.
static const int PACKED_NO_TANGENT = -32767;

struct VertexOutput
{
	float4 clip : SV_Position;
	float3 worldPosition : TEXCOORD0;
	float3 worldNormal : TEXCOORD1;
	float2 uv : TEXCOORD2;
	float2 uv1 : TEXCOORD3;
	// xyz world-space tangent (unit, or zero without vertex tangents), w bitangent sign
	float4 worldTangent : TEXCOORD4;
	// cube root of the instance's volume scale (the geometric mean of its three axis lengths): turns a thickness in model
	// units into world units; exact for a uniform scale, an average for a non-uniform one. Negative when the instance mirrors.
	float worldScale : TEXCOORD5;
};

// UV of a material texture slot: the slot's UV set, then its KHR_texture_transform (a 2 x 3 matrix, identity by default).
float2 SlotUv(uint slot, float2 uv0, float2 uv1)
{
	const float4 matrixRows = g_Material.uvMatrix[slot];
	const float4 translations = g_Material.uvTranslation[slot / 2];
	const float2 translation = (slot & 1) == 0 ? translations.xy : translations.zw;
	const float2 uv = (asuint(g_Material.clearcoat.w) & (1u << slot)) != 0 ? uv1 : uv0;

	return float2(dot(matrixRows.xy, uv), dot(matrixRows.zw, uv)) + translation;
}

// The unit direction of an octahedral code (EncodeOctahedral in PackedVertex.h): the corners of the square [-1, 1]^2 fold
// back under the octahedron |x| + |y| + |z| = 1.
float3 OctahedralDecode(float2 code)
{
	float3 direction = float3(code, 1.0 - abs(code.x) - abs(code.y));
	const float fold = saturate(-direction.z);
	direction.x += direction.x >= 0.0 ? -fold : fold;
	direction.y += direction.y >= 0.0 ? -fold : fold;

	return normalize(direction);
}

// xyz the unit tangent, w the bitangent sign (the lowest bit of the 16-bit y value); all zero for a vertex without a tangent.
float4 DecodeTangent(float2 code)
{
	const int2 bits = int2(round(code * 32767.0));

	if (bits.x == PACKED_NO_TANGENT && bits.y == PACKED_NO_TANGENT)
	{
		return float4(0.0, 0.0, 0.0, 0.0);
	}

	return float4(OctahedralDecode(code), (bits.y & 1) != 0 ? -1.0 : 1.0);
}

VertexOutput VSModel(VertexInput input)
{
	const DrawConstantsVertex draw = g_Instances[input.instanceIndex];
	const float4 local = float4(input.position, 1.0);
	const float3 world = float3(dot(draw.worldRow0, local), dot(draw.worldRow1, local), dot(draw.worldRow2, local));

	const float3 localNormal = OctahedralDecode(input.normal);
	const float4 localTangent = DecodeTangent(input.tangent);
	const float3 normal = float3
	(
		dot(draw.normalRow0.xyz, localNormal),
		dot(draw.normalRow1.xyz, localNormal),
		dot(draw.normalRow2.xyz, localNormal)
	);

	VertexOutput output;
	output.clip = mul(g_View.viewProjection, float4(world, 1.0));
	output.worldPosition = world;
	output.worldNormal = normal;
	output.uv = input.uv;
	output.uv1 = input.uv1;
	float3 worldTangent = float3
	(
		dot(draw.worldRow0.xyz, localTangent.xyz),
		dot(draw.worldRow1.xyz, localTangent.xyz),
		dot(draw.worldRow2.xyz, localTangent.xyz)
	);

	// The node's scale is taken out; a vertex without a tangent keeps the zero that says so (CanUseVertexTangent).
	const float tangentSquare = dot(worldTangent, worldTangent);
	worldTangent *= tangentSquare > 0.0 ? rsqrt(tangentSquare) : 0.0;

	// A mirroring transform (negative determinant) turns the handedness of the tangent frame, and the bitangent sign with it.
	const float worldDeterminant = dot(draw.worldRow0.xyz, cross(draw.worldRow1.xyz, draw.worldRow2.xyz));

	output.worldTangent = float4(worldTangent, worldDeterminant < 0.0 ? -localTangent.w : localTangent.w);

	// the mean of all three axes, not the x axis alone (a non-uniform instance scale)
	output.worldScale = pow(abs(worldDeterminant), 1.0 / 3.0) * (worldDeterminant < 0.0 ? -1.0 : 1.0);

	return output;
}

// The tangent space direction a normal map stores, with its scale applied (not normalized). Maps keep x and y only, so z
// is rebuilt from the sample as stored and the scale stretches x and y afterwards, as glTF's normalTexture.scale does.
float3 TangentSpaceNormal(float2 tangentSample, float scale)
{
	const float z = sqrt(saturate(1.0 - dot(tangentSample, tangentSample)));

	return float3(tangentSample * scale, z);
}

// The direction the map turned the normal to. A scale of 0 leaves nothing of a texel that lies in the surface (z = 0): such a
// texel keeps the normal of the surface.
float3 NormalizeMapped(float3 mapped, float3 geometricNormal)
{
	const float mappedSquare = dot(mapped, mapped);

	return mappedSquare > MAPPED_NORMAL_EPSILON ? mapped * rsqrt(mappedSquare) : geometricNormal;
}

// Surface normal with the normal map applied; the tangent frame comes from screen-space derivatives of position and uv. Used
// where the vertex tangent cannot be (CanUseVertexTangent); glTF says to do this when a file has no tangents.
float3 PerturbedNormal
(
	float3 geometricNormal,
	float3 worldPosition,
	float2 uv,
	bool isBackFacing,
	float2 tangentSample,
	float scale
)
{
	const float3 positionDx = ddx(worldPosition);
	const float3 positionDy = ddy(worldPosition);
	const float2 uvDx = ddx(uv);
	const float2 uvDy = ddy(uv);
	const float determinant = uvDx.x * uvDy.y - uvDy.x * uvDx.y;
	const float safeDeterminant = abs(determinant) > TANGENT_DETERMINANT_EPSILON ? determinant : TANGENT_DETERMINANT_EPSILON;
	float3 tangent = (uvDy.y * positionDx - uvDx.y * positionDy) / safeDeterminant;
	// The direction of growing v on the surface. glTF's v grows down the image, the normal map's green points up the image.
	const float3 towardsDecreasingV = -(uvDx.x * positionDy - uvDy.x * positionDx) / safeDeterminant;
	tangent -= geometricNormal * dot(geometricNormal, tangent);
	const float tangentSquare = dot(tangent, tangent);

	// The texture coordinates do not change along the surface: there is no tangent, and the map has no direction to lean to.
	if (!(tangentSquare > 0.0))
	{
		return geometricNormal;
	}

	tangent *= rsqrt(tangentSquare);
	float3 bitangent = cross(geometricNormal, tangent);
	// Mirrored UVs (an island flipped in the texture) turn the frame the other way: the sign is what MikkTSpace stores in tangent.w.
	bitangent *= dot(bitangent, towardsDecreasingV) < 0.0 ? -1.0 : 1.0;

	if (isBackFacing)
	{
		// The normal arrives flipped on the back of a double-sided surface; tangent and bitangent flip with it (as the glTF sample
		// viewer does), the same frame the vertex tangent path builds.
		tangent = -tangent;
		bitangent = -bitangent;
	}

	const float3 local = TangentSpaceNormal(tangentSample, scale);

	return NormalizeMapped(tangent * local.x + bitangent * local.y + geometricNormal * local.z, geometricNormal);
}

// The same with the tangent frame of the vertices (MikkTSpace or the file's TANGENT attribute): bitangent = cross(normal, tangent) * sign.
// On a back face the normal arrives flipped; the frame flips with it (tangent, bitangent and normal all negated, as the glTF sample
// viewer does): the bitangent is built from the flipped normal and the original tangent, the tangent itself is negated.
float3 PerturbedNormalFromTangent
(
	float3 geometricNormal,
	float4 worldTangent,
	bool isBackFacing,
	float2 tangentSample,
	float scale
)
{
	const float3 inPlane = worldTangent.xyz - geometricNormal * dot(geometricNormal, worldTangent.xyz);
	const float inPlaneSquare = dot(inPlane, inPlane);

	// a tangent along the normal says nothing about the surface
	if (!(inPlaneSquare > 0.0))
	{
		return geometricNormal;
	}

	const float3 tangent = inPlane * rsqrt(inPlaneSquare);
	const float3 bitangent = cross(geometricNormal, tangent) * worldTangent.w;
	const float3 frameTangent = isBackFacing ? -tangent : tangent;
	const float3 local = TangentSpaceNormal(tangentSample, scale);

	return NormalizeMapped(frameTangent * local.x + bitangent * local.y + geometricNormal * local.z, geometricNormal);
}

// Vertex tangents describe UV set 0 as authored: they are used when the model has them and the normal texture reads set 0 without
// a rotation or scale that would turn the frame; otherwise the frame comes from the screen-space derivatives of the transformed UV.
bool CanUseVertexTangent(uint slot, float4 worldTangent)
{
	const float4 matrixRows = g_Material.uvMatrix[slot];
	const bool isPlain = (asuint(g_Material.clearcoat.w) & (1u << slot)) == 0 &&
		abs(matrixRows.x - 1.0) < 1e-4 &&
		abs(matrixRows.w - 1.0) < 1e-4 &&
		abs(matrixRows.y) < 1e-4 &&
		abs(matrixRows.z) < 1e-4;

	return isPlain && dot(worldTangent.xyz, worldTangent.xyz) > 0.25;
}

// The opaque scene at a blur level, `lod` in levels (0 = sharp, fractions blend two levels). The levels live in one atlas: level 0
// at the left, the others stacked in a column to its right, each half the size of the one before (SceneColorAtlas.h). Reads stay
// half a texel inside their level, so no level bleeds into its neighbour.
float3 SampleSceneColor(float2 uv, float lod)
{
	const float2 picture = g_Transmission_Constants.picture.xy;
	const float levelCount = g_Transmission_Constants.picture.z;
	const float2 atlasSize = float2(picture.x + max(1.0, floor(picture.x * 0.5)), picture.y);
	const float clampedLod = clamp(lod, 0.0, levelCount - 1.0);
	const uint firstLevel = (uint)floor(clampedLod);
	const float blend = clampedLod - (float)firstLevel;
	float3 result = float3(0.0, 0.0, 0.0);

	for (uint tap = 0; tap < 2; ++tap)
	{
		const uint level = min(firstLevel + tap, (uint)levelCount - 1);
		float2 origin = float2(0.0, 0.0);

		if (level > 0)
		{
			origin = float2(picture.x, 0.0);

			for (uint k = 1; k < level; ++k)
			{
				origin.y += max(1.0, floor(picture.y / (float)(1u << k)));
			}
		}

		const float2 size = level == 0 ? picture : max(float2(1.0, 1.0), floor(picture / (float)(1u << level)));

		const float2 texel = clamp(uv * size, 0.5, size - 0.5);
		const float3 color = g_SceneColor.SampleLevel(g_SceneColorSampler, (origin + texel) / atlasSize, 0).rgb;
		result += color * (tap == 0 ? 1.0 - blend : blend);
	}

	return result;
}

// Everything the PBR pixel shaders share.
//
// Parameters:
//   - `isTransmissive` and `isMasked` are constants of the entry points below.
//     The other branches are removed when it is compiled.
//   - The transmission entry adds the refracted opaque scene as the transmitted light.
//   - `isFrontFace` is the rasteriser's answer for counter-clockwise front faces.
//
// Alpha test:
//   - Only the entries with `isMasked` contain the alpha test.
//   - A shader with a discard cannot use early depth testing on tile GPUs (Mali).
//   - So the opaque and blended draws get PSModel, which has no discard. The device has no specialisation constants.
float4 ShadeModel(VertexOutput input, bool isFrontFace, bool isTransmissive, bool isMasked)
{
	// base colour, emissive and specular colour textures are sRGB formats: the sampler already returns linear values
	const float4 baseSample = g_BaseColor.Sample(g_BaseColorSampler, SlotUv(0, input.uv, input.uv1));

	const float4 baseColor = baseSample * g_Material.baseColor;

	if (isMasked && g_Material.emissiveCutoff.w >= 0.0 && baseColor.a < g_Material.emissiveCutoff.w)
	{
		discard;
	}

	const float4 metalRoughSample = g_MetallicRoughness.Sample(g_MetallicRoughnessSampler, SlotUv(1, input.uv, input.uv1));

	const float metallic = saturate(metalRoughSample.b * g_Material.metallicRoughnessNormalOcclusion.x);

	const float mappedRoughness = saturate(metalRoughSample.g * g_Material.metallicRoughnessNormalOcclusion.y);
	const float roughness = max(mappedRoughness, 0.04);

	const float occlusion = lerp
	(
		1.0,
		g_Occlusion.Sample(g_OcclusionSampler, SlotUv(3, input.uv, input.uv1)).r,
		g_Material.metallicRoughnessNormalOcclusion.w
	);

	const float3 emissive =
		g_Emissive.Sample(g_EmissiveSampler, SlotUv(4, input.uv, input.uv1)).rgb * g_Material.emissiveCutoff.rgb;

	float3 geometricNormal = normalize(input.worldNormal);
	// a camera exactly on the surface point leaves no direction: the length is floored so the result stays finite
	const float3 toCamera = g_Frame.cameraPosition.xyz - input.worldPosition;
	const float3 view = toCamera * rsqrt(max(dot(toCamera, toCamera), 1e-16));
	const uint features = asuint(g_Material.dielectric.w);
	// Only a double-sided material shows a back. Its pipeline takes counter-clockwise triangles as fronts for every instance,
	// while a mirrored instance shows its fronts clockwise. The normal's own direction says nothing: it may lean away on a front.
	const bool isMirrored = input.worldScale < 0.0;
	const bool isBackFacing = (features & PBR_FEATURE_DOUBLE_SIDED) != 0 && isFrontFace == isMirrored;

	if (isBackFacing)
	{
		// shade the side that faces the camera
		geometricNormal = -geometricNormal;
	}

	// The feature bits come from the material's constants, so every pixel of a draw takes the same side of the branches below
	// and the samples inside them keep their screen-space derivatives.
	float3 normal = geometricNormal;

	if ((features & PBR_FEATURE_NORMAL_MAP) != 0)
	{
		const float2 normalUv = SlotUv(2, input.uv, input.uv1);
		const float2 normalSample = g_Normal.Sample(g_NormalSampler, normalUv).xy * 2.0 - 1.0;

		if (CanUseVertexTangent(2, input.worldTangent))
		{
			normal = PerturbedNormalFromTangent
			(
				geometricNormal,
				input.worldTangent,
				isBackFacing,
				normalSample,
				g_Material.metallicRoughnessNormalOcclusion.z
			);
		}
		else
		{
			normal = PerturbedNormal
			(
				geometricNormal,
				input.worldPosition,
				normalUv,
				isBackFacing,
				normalSample,
				g_Material.metallicRoughnessNormalOcclusion.z
			);
		}
	}

	// KHR_materials_specular on top of the IOR: strength from the alpha channel, colour from the colour texture.
	float specularStrength = g_Material.dielectric.y;
	float3 specularColor = g_Material.specularColor.rgb;

	if ((features & PBR_FEATURE_SPECULAR) != 0)
	{
		specularStrength *= g_SpecularStrength.Sample(g_SpecularStrengthSampler, SlotUv(5, input.uv, input.uv1)).a;
		specularColor *= g_SpecularColor.Sample(g_SpecularColorSampler, SlotUv(6, input.uv, input.uv1)).rgb;
	}

	PbrSurface surface;
	surface.baseColor = baseColor.rgb;
	surface.metallic = metallic;
	surface.roughness = roughness;
	surface.dielectricF0 = min(g_Material.dielectric.x * specularColor, 1.0) * specularStrength;
	surface.dielectricF90 = specularStrength;
	surface.occlusion = occlusion;
	surface.emissive = emissive;
	// KHR_materials_clearcoat: weight from red, roughness from green, its own normal map.
	surface.clearcoat = 0.0;
	surface.clearcoatRoughness = 0.04;
	surface.clearcoatNormal = normal;

	if ((features & PBR_FEATURE_CLEARCOAT) != 0)
	{
		surface.clearcoat =
			saturate(g_Material.clearcoat.x * g_Clearcoat.Sample(g_ClearcoatSampler, SlotUv(7, input.uv, input.uv1)).r);

		surface.clearcoatRoughness = clamp
		(
			g_Material.clearcoat.y * g_ClearcoatRoughness
				.Sample(g_ClearcoatRoughnessSampler, SlotUv(8, input.uv, input.uv1))
				.g,
			0.04,
			1.0
		);

		// a coat without its own normal map lies flat on the surface
		surface.clearcoatNormal = geometricNormal;

		if ((features & PBR_FEATURE_CLEARCOAT_NORMAL) != 0)
		{
			const float2 coatUv = SlotUv(9, input.uv, input.uv1);
			const float2 coatNormalSample = g_ClearcoatNormal.Sample(g_ClearcoatNormalSampler, coatUv).xy * 2.0 - 1.0;
			surface.clearcoatNormal = PerturbedNormal
			(
				geometricNormal,
				input.worldPosition,
				coatUv,
				isBackFacing,
				coatNormalSample,
				g_Material.clearcoat.z
			);
		}
	}

	// KHR_materials_sheen: the factors, times the sheen texture's colour (rgb) and roughness (alpha) where the slot holds them.
	surface.sheenColor = float3(0.0, 0.0, 0.0);
	surface.sheenRoughness = 0.0;

	if ((features & PBR_FEATURE_SHEEN) != 0)
	{
		surface.sheenColor = g_Material.sheen.rgb;
		surface.sheenRoughness = g_Material.sheen.w;

		if ((features & (PBR_FEATURE_SHEEN_COLOR_MAP | PBR_FEATURE_SHEEN_ROUGHNESS_MAP)) != 0)
		{
			const float4 sheenSample = g_Sheen.Sample(g_SheenSampler, SlotUv(11, input.uv, input.uv1));

			if ((features & PBR_FEATURE_SHEEN_COLOR_MAP) != 0)
			{
				surface.sheenColor *= sheenSample.rgb;
			}

			if ((features & PBR_FEATURE_SHEEN_ROUGHNESS_MAP) != 0)
			{
				surface.sheenRoughness *= sheenSample.a;
			}
		}
	}

	if (isTransmissive)
	{
		// One sample serves the transmission (red) and the thickness (green); a part the image does not hold is its factor alone.
		float4 transmissionSample = float4(1.0, 1.0, 1.0, 1.0);

		if ((features & (PBR_FEATURE_TRANSMISSION_MAP | PBR_FEATURE_THICKNESS_MAP)) != 0)
		{
			transmissionSample = g_Transmission.Sample(g_TransmissionSampler, SlotUv(10, input.uv, input.uv1));
		}

		const float transmissionMap = (features & PBR_FEATURE_TRANSMISSION_MAP) != 0 ? transmissionSample.r : 1.0;
		const float thicknessMap = (features & PBR_FEATURE_THICKNESS_MAP) != 0 ? transmissionSample.g : 1.0;
		// KHR_materials_transmission: the dielectric part passes (transmission) of its light instead of diffusing it; the rest of the
		// surface (specular reflection, metal, clear coat) is lit as usual.
		const float transmission = saturate(g_Material.transmission.x * transmissionMap);

		float3 color = ShadePbrSurfaceWeighted(surface, input.worldPosition, normal, view, 1.0 - transmission);

		// KHR_materials_volume: the thickness (model units, scaled to the world) sets how far the ray goes through the object.
		const float thickness = g_Material.transmission.y * thicknessMap * abs(input.worldScale);
		const float ior = max(g_Material.transmission.w, 1.0);
		const float3 refracted = refract(-view, normal, 1.0 / ior);
		// Total internal reflection leaves no refracted direction: the ray goes straight on.
		const float3 ray = dot(refracted, refracted) > 1e-8 ? normalize(refracted) * thickness : -view * thickness;
		const float4 exitClip = mul(g_Transmission_Constants.viewProjection, float4(input.worldPosition + ray, 1.0));

		// An exit point behind the camera (w <= 0, a thick object close to it) has no screen position: the ray ends at the
		// entry pixel instead of at a mirrored or infinite uv.
		const float4 entryClip = mul(g_Transmission_Constants.viewProjection, float4(input.worldPosition, 1.0));
		const float2 entryUv = entryClip.xy / max(entryClip.w, 1e-4) * float2(0.5, -0.5) + 0.5;
		const float2 exitUv = exitClip.w > 1e-4 ? exitClip.xy / exitClip.w * float2(0.5, -0.5) + 0.5 : entryUv;
		// Rough surfaces scatter the refracted rays: a blur level of the scene, more with the IOR (glTF sample viewer's rule).
		// Without the floor of the highlight: perfectly smooth glass shows the scene as it is.
		const float lod = mappedRoughness * saturate(ior * 2.0 - 2.0) * (g_Transmission_Constants.picture.z - 1.0);

		float3 transmitted = SampleSceneColor(saturate(exitUv), lod) * baseColor.rgb;

		// Beer-Lambert: light dims along the ray by the attenuation colour per attenuation distance.
		if (g_Material.transmission.z < 1e30)
		{
			const float3 coefficient = -log(max(g_Material.attenuation.rgb, 1e-4)) / max(g_Material.transmission.z, 1e-6);

			transmitted *= exp(-coefficient * length(ray));
		}

		// What the specular layer of the dielectric part reflects is not transmitted: the same share as for diffuse light.
		const float normalDotView = max(dot(normal, view), 1e-4);
		const float2 brdf = g_BrdfLut.SampleLevel(g_BrdfLutSampler, float2(roughness, normalDotView), 0).rg;
		const float3 reflected = surface.dielectricF0 * brdf.x + surface.dielectricF90 * brdf.y;
		const float passedShare = UnreflectedShare(reflected) * LayersPassedShare(surface, normal, view);
		color += transmitted * transmission * (1.0 - metallic) * passedShare;

		return float4(StorableRadiance(color), 1.0);
	}

	const float3 color = ShadePbrSurface(surface, input.worldPosition, normal, view);

	// Alpha only matters to the blended pipeline; the opaque ones have blending off and the target keeps alpha 1.
	return float4(StorableRadiance(color), g_Material.dielectric.z > 0.5 ? baseColor.a : 1.0);
}

// Opaque and blended materials: no alpha test, so the pipeline keeps early depth testing.
float4 PSModel(VertexOutput input, bool isFrontFace : SV_IsFrontFace)
	: SV_Target0
{
	return ShadeModel(input, isFrontFace, false, false);
}

// Alpha-masked materials (the opaque pass): the same shading with the alpha test.
float4 PSModelMasked(VertexOutput input, bool isFrontFace : SV_IsFrontFace)
	: SV_Target0
{
	return ShadeModel(input, isFrontFace, false, true);
}

// Transmissive materials keep the alpha test: a material can be both masked and transmissive, and this pass draws only
// those few surfaces after the opaque pass.
float4 PSModelTransmission(VertexOutput input, bool isFrontFace : SV_IsFrontFace)
	: SV_Target0
{
	return ShadeModel(input, isFrontFace, true, true);
}

// The glass depth pass and the pass behind glass each draw all their batches with one pipeline that culls nothing, so the
// shader drops the back of a single-sided material.
bool IsHiddenBack(VertexOutput input, bool isFrontFace)
{
	const bool isMirrored = input.worldScale < 0.0;
	const bool isDoubleSided = (asuint(g_Material.dielectric.w) & PBR_FEATURE_DOUBLE_SIDED) != 0;

	return !isDoubleSided && isFrontFace == isMirrored;
}

// Depth only: the glass that PSModelTransmission will show, so without hidden backs and with the same alpha test.
void PSGlassDepth(VertexOutput input, bool isFrontFace : SV_IsFrontFace)
{
	const float alpha = g_BaseColor.Sample(g_BaseColorSampler, SlotUv(0, input.uv, input.uv1)).a * g_Material.baseColor.a;

	if (alpha < g_Material.emissiveCutoff.w || IsHiddenBack(input, isFrontFace))
	{
		discard;
	}
}

// Blended materials in the picture the glass refracts: only what lies behind the nearest glass of the pixel. The transparent
// pass draws the rest over the glass, with the opposite depth test (nearer than the glass). Where no glass covers the pixel
// (the cleared depth) the surface stays: a refracted ray may end there.
float4 PSModelBehindGlass(VertexOutput input, bool isFrontFace : SV_IsFrontFace)
	: SV_Target0
{
	// shaded before the discard, so the texture samples keep their screen-space derivatives
	const float4 color = ShadeModel(input, isFrontFace, false, false);
	const float glassDepth = g_SceneColor.Load(int3(input.clip.xy, 0)).r;
	const bool isBeforeGlass = glassDepth < 1.0 && input.clip.z < glassDepth;

	if (isBeforeGlass || IsHiddenBack(input, isFrontFace))
	{
		discard;
	}

	return color;
}

// Shadow pass: the model's vertex transform with the light's view-projection (the viewer pushes that matrix as g_View.viewProjection).
float4 VSShadow(VertexInput input)
	: SV_Position
{
	const DrawConstantsVertex draw = g_Instances[input.instanceIndex];
	const float4 local = float4(input.position, 1.0);
	const float3 world = float3(dot(draw.worldRow0, local), dot(draw.worldRow1, local), dot(draw.worldRow2, local));

	return mul(g_View.viewProjection, float4(world, 1.0));
}

// Depth only: the rasteriser writes the depth, the shader has nothing to return.
void PSShadow() {}

// Shadow pass for alpha-masked materials: the same alpha test as PSModelMasked (base colour texture x factor against the cutoff), so
// the cut-out parts of a card cast no shadow. Blended materials do not cast shadows and are skipped by the host.
struct ShadowMaskOutput
{
	float4 clip : SV_Position;
	float2 uv : TEXCOORD0;
	float2 uv1 : TEXCOORD1;
};

ShadowMaskOutput VSShadowMask(VertexInput input)
{
	const DrawConstantsVertex draw = g_Instances[input.instanceIndex];
	const float4 local = float4(input.position, 1.0);
	const float3 world = float3(dot(draw.worldRow0, local), dot(draw.worldRow1, local), dot(draw.worldRow2, local));

	ShadowMaskOutput output;
	output.clip = mul(g_View.viewProjection, float4(world, 1.0));
	output.uv = input.uv;
	output.uv1 = input.uv1;

	return output;
}

void PSShadowMask(ShadowMaskOutput input)
{
	const float alpha = g_BaseColor.Sample(g_BaseColorSampler, SlotUv(0, input.uv, input.uv1)).a * g_Material.baseColor.a;

	if (alpha < g_Material.emissiveCutoff.w)
	{
		discard;
	}
}

struct BackgroundOutput
{
	float4 clip : SV_Position;
	float3 direction : TEXCOORD0; // world-space view ray, interpolated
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

float4 PSBackground(BackgroundOutput input)
	: SV_Target0
{
	return float4(BackdropRadiance(input.direction), 1.0);
}
