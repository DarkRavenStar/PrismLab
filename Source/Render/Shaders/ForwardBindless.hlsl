// Source/Render/Shaders/ForwardBindless.hlsl
// The forward shader of Forward.hlsl in the bindless model of the native Vulkan backend: no per-draw descriptor sets.
//
// Bindings:
//   - One global heap (set 0: sampled images, samplers, storage buffers) is bound once per pipeline.
//   - The push constants say where this pass's tables are.
//
// Two variants of the same code:
//   - *Heap: the instance, material and frame tables are storage buffers of the heap, named by their heap index.
//   - *Address: the same tables read through 64-bit buffer device addresses (the buffer-address tier).
//
// Limits:
//   - SPIR-V only (Vulkan 1.3 target). Direct3D 12 keeps Forward.hlsl.
//
// shader: VSBindlessHeap vs vulkan1.3
// shader: PSBindlessHeap ps vulkan1.3
// shader: VSBindlessAddress vs vulkan1.3
// shader: PSBindlessAddress ps vulkan1.3
//
// The *NoTangent entries are the same code without the tangent:
//   - No vertex attribute 4 and no worldTangent interpolant.
//   - So the 4-byte tangent is not fetched, and there is one float4 interpolant less.
//   - The renderer draws them when no material has a normal map.
//   - They are separate entries because the vertex input and output structs differ (HLSL has no generics here).
//   - The shared body is EvaluateBindlessSurfaceFrom in BindlessCommon.hlsli.
// shader: VSBindlessHeapNoTangent vs vulkan1.3
// shader: PSBindlessHeapNoTangent ps vulkan1.3
// shader: VSBindlessAddressNoTangent vs vulkan1.3
// shader: PSBindlessAddressNoTangent ps vulkan1.3

#include "BindlessCommon.hlsli"
#include "ForwardShading.hlsli"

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
	// Preserve the zero sentinel; normalize the SNORM8 direction before transforming it.
	const float3 tangent =
		dot(input.tangent.xyz, input.tangent.xyz) > 0.0 ? normalize(input.tangent.xyz) : float3(0.0, 0.0, 0.0);

	// the tangent turns with the instance like the normal; the sign passes through
	output.worldTangent = float4(dot(row0.xyz, tangent), dot(row1.xyz, tangent), dot(row2.xyz, tangent), input.tangent.w);

	return output;
}

VertexOutputNoTangent TransformVertexNoTangent
(
	VertexInputNoTangent input,
	float4 row0,
	float4 row1,
	float4 row2,
	uint material,
	float4x4 viewProjection
)
{
	const float4 local = float4(input.position, 1.0);
	const float3 world = float3(dot(row0, local), dot(row1, local), dot(row2, local));
	const float3 normal = float3(dot(row0.xyz, input.normal), dot(row1.xyz, input.normal), dot(row2.xyz, input.normal));

	VertexOutputNoTangent output;
	output.clip = mul(viewProjection, float4(world, 1.0));
	output.worldPosition = world;
	output.worldNormal = normal;
	output.material = material;
	output.uv = input.uv;

	return output;
}

// The view-projection of the push constants (BindlessCommon.hlsli): the same rows the frame table holds at its start, without
// a memory load per vertex.
float4x4 PushedViewProjection()
{
	return float4x4
	(
		g_Push.viewProjectionRows[0],
		g_Push.viewProjectionRows[1],
		g_Push.viewProjectionRows[2],
		g_Push.viewProjectionRows[3]
	);
}

VertexOutput VSBindlessHeap(VertexInput input)
{
	const uint instance = input.instanceRow * BINDLESS_INSTANCE_BYTES;
	const float4x4 viewProjection = PushedViewProjection();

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
	const float4x4 viewProjection = PushedViewProjection();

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

VertexOutputNoTangent VSBindlessHeapNoTangent(VertexInputNoTangent input)
{
	const uint instance = input.instanceRow * BINDLESS_INSTANCE_BYTES;
	const float4x4 viewProjection = PushedViewProjection();

	return TransformVertexNoTangent
	(
		input,
		LoadHeap(g_Push.instanceBuffer, instance + BINDLESS_INSTANCE_ROW0_OFFSET),
		LoadHeap(g_Push.instanceBuffer, instance + BINDLESS_INSTANCE_ROW1_OFFSET),
		LoadHeap(g_Push.instanceBuffer, instance + BINDLESS_INSTANCE_ROW2_OFFSET),
		LoadHeapUint(g_Push.instanceBuffer, instance + BINDLESS_INSTANCE_MATERIAL_OFFSET),
		viewProjection
	);
}

VertexOutputNoTangent VSBindlessAddressNoTangent(VertexInputNoTangent input)
{
	const uint instance = input.instanceRow * BINDLESS_INSTANCE_BYTES;
	const float4x4 viewProjection = PushedViewProjection();

	return TransformVertexNoTangent
	(
		input,
		LoadAddress(g_Push.instances, instance + BINDLESS_INSTANCE_ROW0_OFFSET),
		LoadAddress(g_Push.instances, instance + BINDLESS_INSTANCE_ROW1_OFFSET),
		LoadAddress(g_Push.instances, instance + BINDLESS_INSTANCE_ROW2_OFFSET),
		LoadAddressUint(g_Push.instances, instance + BINDLESS_INSTANCE_MATERIAL_OFFSET),
		viewProjection
	);
}

float4 ShadeBindless
(
	VertexOutput input,
	BindlessMaterial material,
	float3 camera,
	float3 lightDirection,
	float3 lightColor,
	float3 ambient
)
{
	const BindlessSurface surface = EvaluateBindlessSurface(input, material);

	return ShadeForwardMaterial
	(
		surface.baseColor,
		surface.metallic,
		surface.roughness,
		surface.normal,
		input.worldPosition,
		camera,
		lightDirection,
		lightColor,
		ambient,
		surface.occlusion,
		surface.emissive
	);
}

float4 PSBindlessHeap(VertexOutput input)
	: SV_Target0
{
	return ShadeBindless
	(
		input,
		LoadMaterialHeap(input.material),
		LoadHeap(g_Push.frameBuffer, BINDLESS_FRAME_CAMERA_POSITION_OFFSET).xyz,
		LoadHeap(g_Push.frameBuffer, BINDLESS_FRAME_LIGHT_DIRECTION_OFFSET).xyz,
		LoadHeap(g_Push.frameBuffer, BINDLESS_FRAME_LIGHT_COLOR_OFFSET).xyz,
		LoadHeap(g_Push.frameBuffer, BINDLESS_FRAME_AMBIENT_COLOR_OFFSET).xyz
	);
}

float4 PSBindlessAddress(VertexOutput input)
	: SV_Target0
{
	return ShadeBindless
	(
		input,
		LoadMaterialAddress(input.material),
		LoadAddress(g_Push.frame, BINDLESS_FRAME_CAMERA_POSITION_OFFSET).xyz,
		LoadAddress(g_Push.frame, BINDLESS_FRAME_LIGHT_DIRECTION_OFFSET).xyz,
		LoadAddress(g_Push.frame, BINDLESS_FRAME_LIGHT_COLOR_OFFSET).xyz,
		LoadAddress(g_Push.frame, BINDLESS_FRAME_AMBIENT_COLOR_OFFSET).xyz
	);
}

float4 ShadeBindlessNoTangent
(
	VertexOutputNoTangent input,
	BindlessMaterial material,
	float3 camera,
	float3 lightDirection,
	float3 lightColor,
	float3 ambient
)
{
	const BindlessSurface surface = EvaluateBindlessSurfaceNoTangent(input, material);

	return ShadeForwardMaterial
	(
		surface.baseColor,
		surface.metallic,
		surface.roughness,
		surface.normal,
		input.worldPosition,
		camera,
		lightDirection,
		lightColor,
		ambient,
		surface.occlusion,
		surface.emissive
	);
}

float4 PSBindlessHeapNoTangent(VertexOutputNoTangent input)
	: SV_Target0
{
	return ShadeBindlessNoTangent
	(
		input,
		LoadMaterialHeap(input.material),
		LoadHeap(g_Push.frameBuffer, BINDLESS_FRAME_CAMERA_POSITION_OFFSET).xyz,
		LoadHeap(g_Push.frameBuffer, BINDLESS_FRAME_LIGHT_DIRECTION_OFFSET).xyz,
		LoadHeap(g_Push.frameBuffer, BINDLESS_FRAME_LIGHT_COLOR_OFFSET).xyz,
		LoadHeap(g_Push.frameBuffer, BINDLESS_FRAME_AMBIENT_COLOR_OFFSET).xyz
	);
}

float4 PSBindlessAddressNoTangent(VertexOutputNoTangent input)
	: SV_Target0
{
	return ShadeBindlessNoTangent
	(
		input,
		LoadMaterialAddress(input.material),
		LoadAddress(g_Push.frame, BINDLESS_FRAME_CAMERA_POSITION_OFFSET).xyz,
		LoadAddress(g_Push.frame, BINDLESS_FRAME_LIGHT_DIRECTION_OFFSET).xyz,
		LoadAddress(g_Push.frame, BINDLESS_FRAME_LIGHT_COLOR_OFFSET).xyz,
		LoadAddress(g_Push.frame, BINDLESS_FRAME_AMBIENT_COLOR_OFFSET).xyz
	);
}
