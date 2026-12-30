// Source/Render/Shaders/BindlessCommon.hlsli
// What the bindless forward shaders of the native Vulkan backend share: ForwardBindless.hlsl (one directional light, ambient) and
// ForwardEnvironmentBindless.hlsl (image based lighting).
//
// What is here:
//   - The push constants and the heap (set 0: sampled images, samplers, storage buffers).
//   - The readers of the three tables (heap-index and buffer-address variants).
//   - The vertex interface.
//   - The one place that reads a material: its factors times its textures, as glTF 2.0 defines them.
//   - Those textures are base colour, metallic-roughness, normal, occlusion and emissive.
//
// Use:
//   - A shader only lights the BindlessSurface this file returns.
//   - SPIR-V only (Vulkan 1.3 target).

#pragma once

#include "BindlessTableLayout.hlsli"

struct BindlessPushConstants
{
	uint64_t instances; // buffer addresses (address variant)
	uint64_t materials;
	uint64_t frame;
	uint instanceBuffer; // heap indices (heap variant)
	uint materialBuffer;
	uint frameBuffer;
	uint materialCount; // rows of the material table, at least 1
	uint specularCube; // heap indices of the environment's prefiltered cube and BRDF table (ForwardEnvironmentBindless.hlsl)
	uint brdfTable;
	// The frame's view-projection rows (byte 48, Renderer.cpp BindlessPushConstants): read once per draw from push constants,
	// which Arm GPUs keep in registers, instead of four frame-table loads per vertex.
	float4 viewProjectionRows[4];
};

[[vk::push_constant]] BindlessPushConstants g_Push;
[[vk::binding(0, 0)]] Texture2D g_Textures[];
[[vk::binding(1, 0)]] SamplerState g_Samplers[];
[[vk::binding(2, 0)]] ByteAddressBuffer g_Buffers[];

float4 LoadHeap(uint buffer, uint offset)
{
	// the index comes from push constants: dynamically uniform
	return asfloat(g_Buffers[buffer].Load4(offset));
}

uint LoadHeapUint(uint buffer, uint offset)
{
	return g_Buffers[buffer].Load(offset);
}

float4 LoadAddress(uint64_t address, uint offset)
{
	return vk::RawBufferLoad<float4>(address + offset, 16);
}

uint LoadAddressUint(uint64_t address, uint offset)
{
	return vk::RawBufferLoad<uint>(address + offset, 4);
}

struct VertexInput
{
	float3 position : TEXCOORD0;
	float3 normal : TEXCOORD1;
	float2 uv : TEXCOORD2;
	uint instanceRow : TEXCOORD3;
	// glTF TANGENT (xyz, w = bitangent sign); all zero when the mesh has none
	float4 tangent : TEXCOORD4;
};

struct VertexOutput
{
	float4 clip : SV_Position;
	float3 worldPosition : TEXCOORD0;
	float3 worldNormal : TEXCOORD1;
	nointerpolation uint material : TEXCOORD2;
	float2 uv : TEXCOORD3;
	float4 worldTangent : TEXCOORD4;
};

// The same stages without the tangent: no vertex attribute 4 and no worldTangent interpolant. Drawn while no material has a
// normal map (Renderer::m_HasNormalMaps is false). A normal map read through it still works: the pixel shader derives the frame
// from the screen-space derivatives, as for a mesh without tangents.
struct VertexInputNoTangent
{
	float3 position : TEXCOORD0;
	float3 normal : TEXCOORD1;
	float2 uv : TEXCOORD2;
	uint instanceRow : TEXCOORD3;
};

struct VertexOutputNoTangent
{
	float4 clip : SV_Position;
	float3 worldPosition : TEXCOORD0;
	float3 worldNormal : TEXCOORD1;
	nointerpolation uint material : TEXCOORD2;
	float2 uv : TEXCOORD3;
};

// The byte offset of a material row. An id past the table reads its last row, not whatever lies behind the buffer.
uint MaterialOffset(uint material)
{
	return min(material, g_Push.materialCount - 1) * BINDLESS_MATERIAL_BYTES;
}

// One row of the material table (MaterialGPU, RenderTables.h).
struct BindlessMaterial
{
	float4 baseColorMetallic;
	float4 roughnessOcclusionStrength; // x roughness, y occlusion strength
	float4 emissiveNormalScale; // rgb emissive factor (strength applied), w normal scale
	uint4 textureIndices; // base colour, metallic-roughness, normal, occlusion
	uint emissiveTexture;
};

BindlessMaterial LoadMaterialHeap(uint material)
{
	const uint offset = MaterialOffset(material);
	BindlessMaterial row;
	row.baseColorMetallic = LoadHeap(g_Push.materialBuffer, offset + BINDLESS_MATERIAL_BASE_COLOR_METALLIC_OFFSET);
	row.roughnessOcclusionStrength = LoadHeap(g_Push.materialBuffer, offset + BINDLESS_MATERIAL_ROUGHNESS_OFFSET);
	row.emissiveNormalScale = LoadHeap(g_Push.materialBuffer, offset + BINDLESS_MATERIAL_EMISSIVE_NORMAL_SCALE_OFFSET);
	row.textureIndices = g_Buffers[g_Push.materialBuffer].Load4(offset + BINDLESS_MATERIAL_TEXTURE_INDICES_OFFSET);
	row.emissiveTexture = LoadHeapUint(g_Push.materialBuffer, offset + BINDLESS_MATERIAL_EMISSIVE_TEXTURE_OFFSET);

	return row;
}

BindlessMaterial LoadMaterialAddress(uint material)
{
	const uint offset = MaterialOffset(material);
	BindlessMaterial row;
	row.baseColorMetallic = LoadAddress(g_Push.materials, offset + BINDLESS_MATERIAL_BASE_COLOR_METALLIC_OFFSET);
	row.roughnessOcclusionStrength = LoadAddress(g_Push.materials, offset + BINDLESS_MATERIAL_ROUGHNESS_OFFSET);
	row.emissiveNormalScale = LoadAddress(g_Push.materials, offset + BINDLESS_MATERIAL_EMISSIVE_NORMAL_SCALE_OFFSET);
	row.textureIndices = vk::RawBufferLoad<uint4>(g_Push.materials + offset + BINDLESS_MATERIAL_TEXTURE_INDICES_OFFSET, 16);
	row.emissiveTexture = LoadAddressUint(g_Push.materials, offset + BINDLESS_MATERIAL_EMISSIVE_TEXTURE_OFFSET);

	return row;
}

// Texture and sampler descriptors share a heap index. Explicit gradients remain valid across material-dependent branches.
float4 SampleMaterialTexture(uint index, float2 uv, float2 uvDx, float2 uvDy)
{
	return g_Textures[NonUniformResourceIndex(index)].SampleGrad(g_Samplers[NonUniformResourceIndex(index)], uv, uvDx, uvDy);
}

// The material at one pixel, ready to be lit.
struct BindlessSurface
{
	float3 baseColor;
	float metallic;
	float roughness;
	float3 normal; // world space, unit length, with the normal map applied
	float occlusion;
	float3 emissive;
};

static const uint NO_TEXTURE = 0xffffffffu;
// Below this the texture mapping of the pixel (or a tangent) is degenerate and the geometric normal stays.
static const float DEGENERATE_EPSILON = 1e-12;

// The tangent frame of the pixel and the normal map's vector (z the texture's blue channel) turned into a world-space normal. The
// mesh's own tangent (glTF TANGENT, bitangent = cross(normal, tangent.xyz) * tangent.w) when it has one; otherwise the frame is
// derived from the screen-space derivatives of the position and the UV (the glTF sample viewer's fallback).
float3 ApplyNormalMap
(
	float3 geometricNormal,
	float4 meshTangent,
	float3 mapVector,
	float2 uvDx,
	float2 uvDy,
	float3 positionDx,
	float3 positionDy
)
{
	float3 tangent = float3(0.0, 0.0, 0.0);
	float3 bitangent = float3(0.0, 0.0, 0.0);
	bool hasFrame = false;

	if (dot(meshTangent.xyz, meshTangent.xyz) > DEGENERATE_EPSILON)
	{
		tangent = meshTangent.xyz - geometricNormal * dot(geometricNormal, meshTangent.xyz);

		if (dot(tangent, tangent) > DEGENERATE_EPSILON)
		{
			tangent = normalize(tangent);
			bitangent = cross(geometricNormal, tangent) * (meshTangent.w < 0.0 ? -1.0 : 1.0);
			hasFrame = true;
		}
	}

	const float determinant = uvDx.x * uvDy.y - uvDy.x * uvDx.y;

	if (!hasFrame && abs(determinant) > DEGENERATE_EPSILON)
	{
		tangent = (uvDy.y * positionDx - uvDx.y * positionDy) / determinant;
		const float3 decreasingV = -(uvDx.x * positionDy - uvDy.x * positionDx) / determinant;
		tangent -= geometricNormal * dot(geometricNormal, tangent);

		if (dot(tangent, tangent) > DEGENERATE_EPSILON)
		{
			tangent = normalize(tangent);
			bitangent = cross(geometricNormal, tangent);
			bitangent *= dot(bitangent, decreasingV) < 0.0 ? -1.0 : 1.0;
			hasFrame = true;
		}
	}

	if (!hasFrame || dot(mapVector, mapVector) <= DEGENERATE_EPSILON)
	{
		return geometricNormal;
	}

	const float3 local = normalize(mapVector);

	return normalize(tangent * local.x + bitangent * local.y + geometricNormal * local.z);
}

// A material row times its textures, as glTF 2.0 defines it: base colour factor * texture, metallic and roughness factors *
// the texture's blue and green, the normal map's vector (x, y scaled by the normal scale, z read from blue), occlusion mixed by
// its strength, emissive factor * emissive texture (a material without the texture keeps its factor's glow).
BindlessSurface EvaluateBindlessSurfaceFrom
(
	float2 uv,
	float3 worldPosition,
	float3 worldNormal,
	float4 worldTangent,
	BindlessMaterial material
)
{
	const float2 uvDx = ddx(uv);
	const float2 uvDy = ddy(uv);
	// before any branch on the material: derivatives need every pixel of the quad
	const float3 positionDx = ddx(worldPosition);
	const float3 positionDy = ddy(worldPosition);
	BindlessSurface surface;
	surface.baseColor = material.baseColorMetallic.rgb;
	surface.metallic = material.baseColorMetallic.a;
	surface.roughness = material.roughnessOcclusionStrength.x;
	surface.normal = normalize(worldNormal);
	surface.occlusion = 1.0;
	surface.emissive = material.emissiveNormalScale.rgb;

	if (material.textureIndices.x != NO_TEXTURE)
	{
		surface.baseColor *= SampleMaterialTexture(material.textureIndices.x, uv, uvDx, uvDy).rgb;
	}

	if (material.textureIndices.y != NO_TEXTURE)
	{
		const float4 sample = SampleMaterialTexture(material.textureIndices.y, uv, uvDx, uvDy);
		surface.roughness *= sample.g;
		surface.metallic *= sample.b;
	}

	if (material.textureIndices.z != NO_TEXTURE)
	{
		float3 mapVector = SampleMaterialTexture(material.textureIndices.z, uv, uvDx, uvDy).xyz * 2.0 - 1.0;
		mapVector.xy *= material.emissiveNormalScale.w;
		surface.normal = ApplyNormalMap(surface.normal, worldTangent, mapVector, uvDx, uvDy, positionDx, positionDy);
	}

	if (material.textureIndices.w != NO_TEXTURE)
	{
		surface.occlusion = lerp
		(
			1.0,
			SampleMaterialTexture(material.textureIndices.w, uv, uvDx, uvDy).r,
			material.roughnessOcclusionStrength.y
		);
	}

	if (material.emissiveTexture != NO_TEXTURE)
	{
		surface.emissive *= SampleMaterialTexture(material.emissiveTexture, uv, uvDx, uvDy).rgb;
	}

	return surface;
}

BindlessSurface EvaluateBindlessSurface(VertexOutput input, BindlessMaterial material)
{
	return EvaluateBindlessSurfaceFrom(input.uv, input.worldPosition, input.worldNormal, input.worldTangent, material);
}

// A zero tangent is the sentinel of a mesh without one: ApplyNormalMap then derives the frame from the derivatives.
BindlessSurface EvaluateBindlessSurfaceNoTangent(VertexOutputNoTangent input, BindlessMaterial material)
{
	return EvaluateBindlessSurfaceFrom(input.uv, input.worldPosition, input.worldNormal, float4(0.0, 0.0, 0.0, 0.0), material);
}
