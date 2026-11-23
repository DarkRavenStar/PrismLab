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

#include "ForwardShading.hlsli"

// Byte layouts of the tables (the same as Forward.hlsl and Renderer.cpp): InstanceGpu 64 bytes, MaterialGpu 32 bytes,
// FrameConstants 128 bytes (row-major view-projection, then camera position, light direction, light colour, ambient).
static const uint INSTANCE_BYTES = 64;
static const uint MATERIAL_BYTES = 32;

struct BindlessPushConstants
{
    uint64_t instances;  // buffer addresses (address variant)
    uint64_t materials;
    uint64_t frame;
    uint instanceBuffer;  // heap indices (heap variant)
    uint materialBuffer;
    uint frameBuffer;
    uint padding;
};

[[vk::push_constant]] BindlessPushConstants g_Push;
[[vk::binding(2, 0)]] ByteAddressBuffer g_Buffers[];

float4 LoadHeap(uint buffer, uint offset)
{
    return asfloat(g_Buffers[buffer].Load4(offset));  // the index comes from push constants: dynamically uniform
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
    return output;
}

VertexOutput VSBindlessHeap(VertexInput input)
{
    const uint instance = input.instanceRow * INSTANCE_BYTES;
    const float4x4 viewProjection = float4x4
    (
        LoadHeap(g_Push.frameBuffer, 0),
        LoadHeap(g_Push.frameBuffer, 16),
        LoadHeap(g_Push.frameBuffer, 32),
        LoadHeap(g_Push.frameBuffer, 48)
    );
    return TransformVertex
    (
        input,
        LoadHeap(g_Push.instanceBuffer, instance),
        LoadHeap(g_Push.instanceBuffer, instance + 16),
        LoadHeap(g_Push.instanceBuffer, instance + 32),
        LoadHeapUint(g_Push.instanceBuffer, instance + 48),
        viewProjection
    );
}

VertexOutput VSBindlessAddress(VertexInput input)
{
    const uint instance = input.instanceRow * INSTANCE_BYTES;
    const float4x4 viewProjection = float4x4
    (
        LoadAddress(g_Push.frame, 0),
        LoadAddress(g_Push.frame, 16),
        LoadAddress(g_Push.frame, 32),
        LoadAddress(g_Push.frame, 48)
    );
    return TransformVertex
    (
        input,
        LoadAddress(g_Push.instances, instance),
        LoadAddress(g_Push.instances, instance + 16),
        LoadAddress(g_Push.instances, instance + 32),
        LoadAddressUint(g_Push.instances, instance + 48),
        viewProjection
    );
}

float4 PSBindlessHeap(VertexOutput input) : SV_Target0
{
    const uint material = input.material * MATERIAL_BYTES;
    const float4 baseColorMetallic = LoadHeap(g_Push.materialBuffer, material);
    const float4 roughnessPadding = LoadHeap(g_Push.materialBuffer, material + 16);
    return ShadeForward
    (
        baseColorMetallic.rgb,
        baseColorMetallic.a,
        roughnessPadding.x,
        input.worldNormal,
        input.worldPosition,
        LoadHeap(g_Push.frameBuffer, 64).xyz,
        LoadHeap(g_Push.frameBuffer, 80).xyz,
        LoadHeap(g_Push.frameBuffer, 96).xyz,
        LoadHeap(g_Push.frameBuffer, 112).xyz
    );
}

float4 PSBindlessAddress(VertexOutput input) : SV_Target0
{
    const uint material = input.material * MATERIAL_BYTES;
    const float4 baseColorMetallic = LoadAddress(g_Push.materials, material);
    const float4 roughnessPadding = LoadAddress(g_Push.materials, material + 16);
    return ShadeForward
    (
        baseColorMetallic.rgb,
        baseColorMetallic.a,
        roughnessPadding.x,
        input.worldNormal,
        input.worldPosition,
        LoadAddress(g_Push.frame, 64).xyz,
        LoadAddress(g_Push.frame, 80).xyz,
        LoadAddress(g_Push.frame, 96).xyz,
        LoadAddress(g_Push.frame, 112).xyz
    );
}
