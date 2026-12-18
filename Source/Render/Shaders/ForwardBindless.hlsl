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

float4 ShadeBindless(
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
