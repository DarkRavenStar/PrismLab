// Source/Render/Shaders/ForwardBindless.hlsl
// The forward shader of Forward.hlsl in the bindless model of the native Vulkan backend (Aaltonen style): no per-draw
// descriptor sets. One global heap (set 0: sampled images, samplers, storage buffers) is bound once per pipeline; the push
// constants say where this pass's tables are. Two variants of the same code:
//   *Heap     the instance, material and frame tables are storage buffers of the heap, named by their heap index
//   *Address  the same tables read through 64-bit buffer device addresses (the buffer-address tier)
// SPIR-V only (Vulkan 1.3 target): Direct3D 12 keeps Forward.hlsl.
//
// shader: VSBindlessHeap vs vulkan1.3
// shader: PSBindlessHeap ps vulkan1.3
// shader: VSBindlessAddress vs vulkan1.3
// shader: PSBindlessAddress ps vulkan1.3

#include "BindlessTableLayout.hlsli"
#include "ForwardShading.hlsli"

struct BindlessPushConstants
{
	uint64_t instances; // buffer addresses (address variant)
	uint64_t materials;
	uint64_t frame;
	uint instanceBuffer; // heap indices (heap variant)
	uint materialBuffer;
	uint frameBuffer;
	uint materialCount; // rows of the material table, at least 1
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
};

struct VertexOutput
{
	float4 clip : SV_Position;
	float3 worldPosition : TEXCOORD0;
	float3 worldNormal : TEXCOORD1;
	nointerpolation uint material : TEXCOORD2;
	float2 uv : TEXCOORD3;
};

VertexOutput TransformVertex(VertexInput input, float4 row0, float4 row1, float4 row2, uint material, float4x4 viewProjection)
{
	const float4 local = float4(input.position, 1.0);
	const float3 world = float3(dot(row0, local), dot(row1, local), dot(row2, local));
	const float3 normal = float3(dot(row0.xyz, input.normal), dot(row1.xyz, input.normal), dot(row2.xyz, input.normal));

	VertexOutput output;
	output.clip = mul(viewProjection, float4(world, 1.0));
	output.worldPosition = world;
	output.worldNormal = normal;
	output.material = material;
	output.uv = input.uv;

	return output;
}

// The byte offset of a material row. An id past the table reads its last row, not whatever lies behind the buffer.
uint MaterialOffset(uint material)
{
	return min(material, g_Push.materialCount - 1) * BINDLESS_MATERIAL_BYTES;
}

VertexOutput VSBindlessHeap(VertexInput input)
{
	const uint instance = input.instanceRow * BINDLESS_INSTANCE_BYTES;
	const float4x4 viewProjection = float4x4
	(
		LoadHeap(g_Push.frameBuffer, BINDLESS_FRAME_VIEW_PROJECTION_OFFSET),
		LoadHeap(g_Push.frameBuffer, BINDLESS_FRAME_VIEW_PROJECTION_OFFSET + BINDLESS_MATRIX_ROW_BYTES),
		LoadHeap(g_Push.frameBuffer, BINDLESS_FRAME_VIEW_PROJECTION_OFFSET + 2 * BINDLESS_MATRIX_ROW_BYTES),
		LoadHeap(g_Push.frameBuffer, BINDLESS_FRAME_VIEW_PROJECTION_OFFSET + 3 * BINDLESS_MATRIX_ROW_BYTES)
	);

	return TransformVertex
	(
		input,
		LoadHeap(g_Push.instanceBuffer, instance + BINDLESS_INSTANCE_ROW0_OFFSET),
		LoadHeap(g_Push.instanceBuffer, instance + BINDLESS_INSTANCE_ROW1_OFFSET),
		LoadHeap(g_Push.instanceBuffer, instance + BINDLESS_INSTANCE_ROW2_OFFSET),
		LoadHeapUint(g_Push.instanceBuffer, instance + BINDLESS_INSTANCE_MATERIAL_OFFSET),
		viewProjection
	);
}

VertexOutput VSBindlessAddress(VertexInput input)
{
	const uint instance = input.instanceRow * BINDLESS_INSTANCE_BYTES;
	const float4x4 viewProjection = float4x4
	(
		LoadAddress(g_Push.frame, BINDLESS_FRAME_VIEW_PROJECTION_OFFSET),
		LoadAddress(g_Push.frame, BINDLESS_FRAME_VIEW_PROJECTION_OFFSET + BINDLESS_MATRIX_ROW_BYTES),
		LoadAddress(g_Push.frame, BINDLESS_FRAME_VIEW_PROJECTION_OFFSET + 2 * BINDLESS_MATRIX_ROW_BYTES),
		LoadAddress(g_Push.frame, BINDLESS_FRAME_VIEW_PROJECTION_OFFSET + 3 * BINDLESS_MATRIX_ROW_BYTES)
	);

	return TransformVertex
	(
		input,
		LoadAddress(g_Push.instances, instance + BINDLESS_INSTANCE_ROW0_OFFSET),
		LoadAddress(g_Push.instances, instance + BINDLESS_INSTANCE_ROW1_OFFSET),
		LoadAddress(g_Push.instances, instance + BINDLESS_INSTANCE_ROW2_OFFSET),
		LoadAddressUint(g_Push.instances, instance + BINDLESS_INSTANCE_MATERIAL_OFFSET),
		viewProjection
	);
}

// Texture and sampler descriptors share a heap index. Explicit gradients remain valid across material-dependent branches.
float4 SampleMaterialTexture(uint index, float2 uv, float2 uvDx, float2 uvDy)
{
	return g_Textures[NonUniformResourceIndex(index)].SampleGrad(g_Samplers[NonUniformResourceIndex(index)], uv, uvDx, uvDy);
}

float4 ShadeBindless(
	VertexOutput input,
	float4 baseColorMetallic,
	float4 roughnessOcclusionStrength,
	float4 emissiveNormalScale,
	uint4 textureIndices,
	uint emissiveTexture,
	float3 camera,
	float3 lightDirection,
	float3 lightColor,
	float3 ambient
)
{
	static const uint NO_TEXTURE = 0xffffffffu;
	// Below this the texture mapping of the pixel (or the tangent) is degenerate and the geometric normal stays.
	static const float DEGENERATE_EPSILON = 1e-12;
	const float2 uvDx = ddx(input.uv);
	const float2 uvDy = ddy(input.uv);
	const float3 positionDx = ddx(input.worldPosition);
	const float3 positionDy = ddy(input.worldPosition);
	float3 baseColor = baseColorMetallic.rgb;
	float metallic = baseColorMetallic.a;
	float roughness = roughnessOcclusionStrength.x;
	float3 normal = input.worldNormal;
	float occlusion = 1.0;
	float3 emissive = emissiveNormalScale.rgb;

	if (textureIndices.x != NO_TEXTURE)
	{
		baseColor *= SampleMaterialTexture(textureIndices.x, input.uv, uvDx, uvDy).rgb;
	}

	if (textureIndices.y != NO_TEXTURE)
	{
		const float4 sample = SampleMaterialTexture(textureIndices.y, input.uv, uvDx, uvDy);
		roughness *= sample.g;
		metallic *= sample.b;
	}

	if (textureIndices.z != NO_TEXTURE)
	{
		const float2 sample = SampleMaterialTexture(textureIndices.z, input.uv, uvDx, uvDy).xy * 2.0 - 1.0;
		const float determinant = uvDx.x * uvDy.y - uvDy.x * uvDx.y;
		const float3 geometricNormal = normalize(normal);

		if (abs(determinant) > DEGENERATE_EPSILON)
		{
			float3 tangent = (uvDy.y * positionDx - uvDx.y * positionDy) / determinant;
			const float3 decreasingV = -(uvDx.x * positionDy - uvDy.x * positionDx) / determinant;
			tangent -= geometricNormal * dot(geometricNormal, tangent);

			if (dot(tangent, tangent) > DEGENERATE_EPSILON)
			{
				tangent = normalize(tangent);
				float3 bitangent = cross(geometricNormal, tangent);
				bitangent *= dot(bitangent, decreasingV) < 0.0 ? -1.0 : 1.0;
				const float3 local = float3(sample * emissiveNormalScale.w, sqrt(saturate(1.0 - dot(sample, sample))));
				normal = normalize(tangent * local.x + bitangent * local.y + geometricNormal * local.z);
			}
		}
	}

	if (textureIndices.w != NO_TEXTURE)
	{
		occlusion = lerp(1.0, SampleMaterialTexture(textureIndices.w, input.uv, uvDx, uvDy).r, roughnessOcclusionStrength.y);
	}

	if (emissiveTexture != NO_TEXTURE)
	{
		emissive *= SampleMaterialTexture(emissiveTexture, input.uv, uvDx, uvDy).rgb;
	}

	return ShadeForwardMaterial
	(
		baseColor,
		metallic,
		roughness,
		normal,
		input.worldPosition,
		camera,
		lightDirection,
		lightColor,
		ambient,
		occlusion,
		emissive
	);
}

float4 PSBindlessHeap(VertexOutput input)
	: SV_Target0
{
	const uint material = MaterialOffset(input.material);
	return ShadeBindless
	(
		input,
		LoadHeap(g_Push.materialBuffer, material + BINDLESS_MATERIAL_BASE_COLOR_METALLIC_OFFSET),
		LoadHeap(g_Push.materialBuffer, material + BINDLESS_MATERIAL_ROUGHNESS_OFFSET),
		LoadHeap(g_Push.materialBuffer, material + BINDLESS_MATERIAL_EMISSIVE_NORMAL_SCALE_OFFSET),
		g_Buffers[g_Push.materialBuffer].Load4(material + BINDLESS_MATERIAL_TEXTURE_INDICES_OFFSET),
		LoadHeapUint(g_Push.materialBuffer, material + BINDLESS_MATERIAL_EMISSIVE_TEXTURE_OFFSET),
		LoadHeap(g_Push.frameBuffer, BINDLESS_FRAME_CAMERA_POSITION_OFFSET).xyz,
		LoadHeap(g_Push.frameBuffer, BINDLESS_FRAME_LIGHT_DIRECTION_OFFSET).xyz,
		LoadHeap(g_Push.frameBuffer, BINDLESS_FRAME_LIGHT_COLOR_OFFSET).xyz,
		LoadHeap(g_Push.frameBuffer, BINDLESS_FRAME_AMBIENT_COLOR_OFFSET).xyz
	);
}

float4 PSBindlessAddress(VertexOutput input)
	: SV_Target0
{
	const uint material = MaterialOffset(input.material);
	return ShadeBindless
	(
		input,
		LoadAddress(g_Push.materials, material + BINDLESS_MATERIAL_BASE_COLOR_METALLIC_OFFSET),
		LoadAddress(g_Push.materials, material + BINDLESS_MATERIAL_ROUGHNESS_OFFSET),
		LoadAddress(g_Push.materials, material + BINDLESS_MATERIAL_EMISSIVE_NORMAL_SCALE_OFFSET),
		vk::RawBufferLoad<uint4>(g_Push.materials + material + BINDLESS_MATERIAL_TEXTURE_INDICES_OFFSET, 16),
		LoadAddressUint(g_Push.materials, material + BINDLESS_MATERIAL_EMISSIVE_TEXTURE_OFFSET),
		LoadAddress(g_Push.frame, BINDLESS_FRAME_CAMERA_POSITION_OFFSET).xyz,
		LoadAddress(g_Push.frame, BINDLESS_FRAME_LIGHT_DIRECTION_OFFSET).xyz,
		LoadAddress(g_Push.frame, BINDLESS_FRAME_LIGHT_COLOR_OFFSET).xyz,
		LoadAddress(g_Push.frame, BINDLESS_FRAME_AMBIENT_COLOR_OFFSET).xyz
	);
}
