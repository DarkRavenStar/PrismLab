// source/render/device.h
// Device: a thin wrapper over SDL GPU. Resources are plain records in core::HandlePool pools and are named by generational
// handles (a stale handle is detected, never dereferenced). No SDL header is needed by callers; the native pointers are only
// visible through the GetNative functions that device.cpp and renderer.cpp use.
//
// Frame model (one frame in flight, kept simple on purpose): BeginFrame -> Upload* (into a temporary upload ring, copied by
// one copy pass) -> record passes -> EndFrame (submit, wait). The CPU-driven renderer needs nothing more; a later
// frame-graph stage replaces this with several frames in flight.
#pragma once

#include <vector>

#include <core/HandlePool.h>
#include <core/BasicTypes.h>

struct SDL_GPUDevice;
struct SDL_GPUBuffer;
struct SDL_GPUTexture;
struct SDL_GPUSampler;
struct SDL_GPUShader;
struct SDL_GPUGraphicsPipeline;
struct SDL_GPUComputePipeline;
struct SDL_GPUTransferBuffer;
struct SDL_GPUCommandBuffer;

namespace render
{
// ------------------------------------------------------------------------------------------------ named values
constexpr u32 MAX_BUFFERS = 64;
constexpr u32 MAX_TEXTURES = 32;
constexpr u32 MAX_SHADERS = 16;
constexpr u32 MAX_PIPELINES = 16;
constexpr u32 MAX_COMPUTE_PIPELINES = 16;
constexpr u32 UPLOAD_RING_BYTES = 32u * 1024u * 1024u;
constexpr u32 UPLOAD_ALIGNMENT = 16;
constexpr u32 MAX_VERTEX_SLOTS = 4;
constexpr u32 MAX_VERTEX_ATTRIBUTES = 8;

// ------------------------------------------------------------------------------------------------ resources
enum BufferUsage : u32
{
    BUFFER_USAGE_VERTEX = 1,
    BUFFER_USAGE_INDEX = 2,
    BUFFER_USAGE_STORAGE_READ = 4,  // read in a vertex or fragment shader
    BUFFER_USAGE_COMPUTE_READ = 8,  // read-only storage in a compute shader
    BUFFER_USAGE_COMPUTE_WRITE = 16,  // read-write storage in a compute shader
    BUFFER_USAGE_INDIRECT = 32,  // draw arguments
};

struct BufferRes
{
    SDL_GPUBuffer* m_Native = nullptr;
    u32 m_Size = 0;
    u32 m_Usage = 0;
};

enum class TextureFormat : u8
{
    NONE,
    RGBA8,  // R8G8B8A8_UNORM: the colour target of previews and screenshots
    RGBA8_SRGB,  // R8G8B8A8_UNORM_SRGB: colour images (base colour, emissive); sampling returns linear values
    RGBA16F,  // R16G16B16A16_FLOAT: HDR targets of the frame graph
    RGBA32F,  // R32G32B32A32_FLOAT: exact readback (material golden: surface fields, no 8-bit rounding)
    D32F,  // D32_FLOAT
};

enum class TextureKind : u8
{
    TEXTURE_2D,
    CUBE,  // 6 layers, +X -X +Y -Y +Z -Z (see ibl.h)
};

struct TextureRes
{
    SDL_GPUTexture* m_Native = nullptr;
    SDL_GPUSampler* m_Sampler =
        nullptr;  // linear; repeat for 2D RGBA8 (material textures), clamp for sampled-only textures
    u32 m_Width = 0;
    u32 m_Height = 0;
    u32 m_MipLevels = 1;
    TextureFormat m_Format = TextureFormat::NONE;
    TextureKind m_Kind = TextureKind::TEXTURE_2D;
};

enum class ShaderStage : u8
{
    VERTEX,
    FRAGMENT,
};

struct ShaderRes
{
    SDL_GPUShader* m_Native = nullptr;
    ShaderStage m_Stage = ShaderStage::VERTEX;
};

struct PipelineRes
{
    SDL_GPUGraphicsPipeline* m_Native = nullptr;
};

struct ComputePipelineRes
{
    SDL_GPUComputePipeline* m_Native = nullptr;
};

using ComputePipelineHandle = core::Handle<ComputePipelineRes>;
using BufferHandle = core::Handle<BufferRes>;
using TextureHandle = core::Handle<TextureRes>;
using ShaderHandle = core::Handle<ShaderRes>;
using PipelineHandle = core::Handle<PipelineRes>;

struct BufferDesc
{
    const char* m_DebugName = "";
    u32 m_Size = 0;
    u32 m_Usage = 0;
};

struct TextureDesc
{
    const char* m_DebugName = "";
    u32 m_Width = 0;
    u32 m_Height = 0;
    TextureFormat m_Format = TextureFormat::RGBA8;
    TextureKind m_Kind = TextureKind::TEXTURE_2D;
    u32 m_MipLevels = 1;
    bool m_SampledOnly = false;  // filled by uploads and only sampled (model images, environment cube, BRDF table)
};

// Both blobs are given; the one matching the device's backend is used (SPIR-V for Vulkan, DXIL for Direct3D 12).
struct ShaderDesc
{
    const char* m_DebugName = "";
    ShaderStage m_Stage = ShaderStage::VERTEX;
    const char* m_Entry = "main";
    const u8* m_Spirv = nullptr;
    u32 m_SpirvSize = 0;
    const u8* m_Dxil = nullptr;
    u32 m_DxilSize = 0;
    u32 m_StorageBuffers = 0;
    u32 m_UniformBuffers = 0;
    u32 m_Samplers = 0;  // texture + sampler pairs
};

enum class VertexFormat : u8
{
    FLOAT2,
    FLOAT3,
    UINT1,
};

struct VertexSlot
{
    u32 m_Pitch = 0;
    bool m_PerInstance = false;
};

struct VertexAttribute
{
    u32 m_Location = 0;
    u32 m_Slot = 0;
    VertexFormat m_Format = VertexFormat::FLOAT3;
    u32 m_Offset = 0;
};

// A compute pipeline: both blobs given (the one for the backend is used), resource counts as in the shader (SDL compute
// convention: read-only storage t / space0, read-write storage u / space1, uniforms b / space2) and its thread group size.
struct ComputePipelineDesc
{
    const char* m_DebugName = "";
    const char* m_Entry = "main";
    const u8* m_Spirv = nullptr;
    u32 m_SpirvSize = 0;
    const u8* m_Dxil = nullptr;
    u32 m_DxilSize = 0;
    u32 m_ReadOnlyStorageBuffers = 0;
    u32 m_ReadWriteStorageBuffers = 0;
    u32 m_UniformBuffers = 0;
    u32 m_ThreadsX = 1;
    u32 m_ThreadsY = 1;
    u32 m_ThreadsZ = 1;
};

struct PipelineDesc
{
    const char* m_DebugName = "";
    ShaderHandle m_Vertex;
    ShaderHandle m_Fragment;
    VertexSlot m_Slots[MAX_VERTEX_SLOTS];
    u32 m_SlotCount = 0;
    VertexAttribute m_Attributes[MAX_VERTEX_ATTRIBUTES];
    u32 m_AttributeCount = 0;
    TextureFormat m_ColorFormat = TextureFormat::RGBA8;
    TextureFormat m_DepthFormat = TextureFormat::D32F;
    bool m_DepthTest = true;
    bool m_DepthWrite = true;
    bool m_CullBack = true;  // counter-clockwise front faces
};

// ------------------------------------------------------------------------------------------------ capabilities
// Probed once at creation. Verified for the backends the golden test covers (see source/render/BENCHMARKS.md).
struct Capabilities
{
    char m_Driver[16] = {};  // "direct3d12", "vulkan", "metal", ...
    bool m_ShaderSpirv = false;
    bool m_ShaderDxil = false;
    bool m_ColorRgba8 = false;  // R8G8B8A8_UNORM as a colour target and a sampled texture
    bool m_DepthD32F = false;  // D32_FLOAT as a depth target
    bool m_ColorRgba32F = false;  // R32G32B32A32_FLOAT as a colour target
    bool m_ColorRgba16F = false;  // R16G16B16A16_FLOAT as a colour target (HDR targets, later stages)
    bool m_IndirectDraw =
        true;  // SDL GPU has indirect draws; there is no count buffer (needed by the GPU culling tier)
};

// ------------------------------------------------------------------------------------------------ device
struct UploadCopy
{
    u32 m_SourceOffset = 0;
    BufferHandle m_Destination;
    u32 m_DestinationOffset = 0;
    u32 m_Size = 0;
    TextureHandle m_DestinationTexture;  // when set, the copy goes to this texture (m_Size = width x height x 4 bytes)
    u32 m_TextureWidth = 0;
    u32 m_TextureHeight = 0;
    u32 m_TextureMip = 0;
    u32 m_TextureLayer = 0;  // cube face / array layer
};

// A buffer copied to the CPU at the end of the frame (tests, statistics): see QueueBufferReadback.
struct BufferReadback
{
    BufferHandle m_Source;
    u32 m_Size = 0;
    std::vector<u8>* m_Out = nullptr;
};

struct Device
{
    SDL_GPUDevice* m_Native = nullptr;
    Capabilities m_Caps;
    core::HandlePool<BufferRes> m_Buffers;
    core::HandlePool<TextureRes> m_Textures;
    core::HandlePool<ShaderRes> m_Shaders;
    core::HandlePool<PipelineRes> m_Pipelines;
    core::HandlePool<ComputePipelineRes> m_ComputePipelines;
    std::vector<BufferReadback> m_BufferReadbacks;  // queued by QueueBufferReadback, executed by EndFrame
    bool m_OwnsVideoSubsystem = false;

    // Temporary upload ring: one persistent transfer buffer, mapped for the frame, written by bump allocation.
    SDL_GPUTransferBuffer* m_Ring = nullptr;
    u8* m_RingMapped = nullptr;
    u32 m_RingOffset = 0;
    std::vector<UploadCopy> m_PendingCopies;
    SDL_GPUCommandBuffer* m_Command = nullptr;
    u64 m_BytesUploadedThisFrame = 0;
    u32 m_RingFlushesThisFrame = 0;
};

struct DeviceDesc
{
    const char* m_PreferredDriver = nullptr;  // "direct3d12" / "vulkan" / nullptr = SDL's choice
    bool m_Debug = false;
};

// Returns false (and logs) when no GPU device could be created.
bool CreateDevice(Device& device, const DeviceDesc& desc);
void DestroyDevice(Device& device);

BufferHandle CreateBuffer(Device& device, const BufferDesc& desc);
void DestroyBuffer(Device& device, BufferHandle handle);
TextureHandle CreateTexture(Device& device, const TextureDesc& desc);
void DestroyTexture(Device& device, TextureHandle handle);
ShaderHandle CreateShader(Device& device, const ShaderDesc& desc);
void DestroyShader(Device& device, ShaderHandle handle);
PipelineHandle CreatePipeline(Device& device, const PipelineDesc& desc);
void DestroyPipeline(Device& device, PipelineHandle handle);
ComputePipelineHandle CreateComputePipeline(Device& device, const ComputePipelineDesc& desc);
void DestroyComputePipeline(Device& device, ComputePipelineHandle handle);
SDL_GPUComputePipeline* GetNative(const Device& device, ComputePipelineHandle handle);
// Copies the first `size` bytes of `source` into `*out` when EndFrame has waited for the GPU (the frame's work is done by then).
void QueueBufferReadback(Device& device, BufferHandle source, u32 size, std::vector<u8>* out);

SDL_GPUBuffer* GetNative(const Device& device, BufferHandle handle);
SDL_GPUTexture* GetNative(const Device& device, TextureHandle handle);
SDL_GPUGraphicsPipeline* GetNative(const Device& device, PipelineHandle handle);

// ------------------------------------------------------------------------------------------------ frame
bool BeginFrame(Device& device);
// Copies `size` bytes into `destination` at `offset`, through the upload ring. When the ring is full the pending copies are
// executed first (one extra copy pass) and the ring starts over.
bool UploadToBuffer(Device& device, BufferHandle destination, u32 offset, const void* data, u32 size);
// Gives the caller `size` bytes of the ring to fill in place (pack straight into it, no staging vector), recorded as a copy
// to `destination`. Returns nullptr when `size` exceeds the whole ring.
void* BeginUploadToBuffer(Device& device, BufferHandle destination, u32 offset, u32 size);
// Copies tightly packed RGBA8 pixels into a texture through the ring (the texture is a sampled RGBA8 one).
bool UploadToTexture(Device& device, TextureHandle destination, const u8* rgba, u32 width, u32 height);
// One mip level of one layer (cube face): `bytes` bytes of tightly packed pixels of the texture's format.
bool UploadToTextureLevel
(
    Device& device,
    TextureHandle destination,
    const void* pixels,
    u32 bytes,
    u32 width,
    u32 height,
    u32 mip,
    u32 layer
);
// Runs the pending copies as one copy pass.
void FlushUploads(Device& device);
// Submits the frame's command buffer and waits for the GPU. `colorReadback` (optional) is filled with the tightly packed
// pixels of `readTexture` (RGBA8: 4 bytes, RGBA32F: 16 bytes per pixel) after the frame's passes.
bool EndFrame(Device& device, TextureHandle readTexture, std::vector<u8>* colorReadback);
}  // namespace render
