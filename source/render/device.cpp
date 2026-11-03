// source/render/device.cpp
// SDL GPU device wrapper: handle pools, capability probe, upload ring, frame submit and readback.
#include "device.h"

#include <algorithm>
#include <cstdio>
#include <cstring>

#include <SDL3/SDL.h>
#include <SDL3/SDL_gpu.h>
#include <core/Log.h>
#include <profile/Profile.h>

namespace render
{
namespace
{
SDL_GPUTextureFormat ToSdl(TextureFormat format)
{
    switch (format)
    {
        case TextureFormat::RGBA8:
            return SDL_GPU_TEXTUREFORMAT_R8G8B8A8_UNORM;
        case TextureFormat::RGBA8_SRGB:
            return SDL_GPU_TEXTUREFORMAT_R8G8B8A8_UNORM_SRGB;
        case TextureFormat::RGBA16F:
            return SDL_GPU_TEXTUREFORMAT_R16G16B16A16_FLOAT;
        case TextureFormat::RGBA32F:
            return SDL_GPU_TEXTUREFORMAT_R32G32B32A32_FLOAT;
        case TextureFormat::D32F:
            return SDL_GPU_TEXTUREFORMAT_D32_FLOAT;
        case TextureFormat::NONE:
            break;
    }
    return SDL_GPU_TEXTUREFORMAT_INVALID;
}

SDL_GPUVertexElementFormat ToSdl(VertexFormat format)
{
    switch (format)
    {
        case VertexFormat::FLOAT2:
            return SDL_GPU_VERTEXELEMENTFORMAT_FLOAT2;
        case VertexFormat::FLOAT3:
            return SDL_GPU_VERTEXELEMENTFORMAT_FLOAT3;
        case VertexFormat::UINT1:
            return SDL_GPU_VERTEXELEMENTFORMAT_UINT;
    }
    return SDL_GPU_VERTEXELEMENTFORMAT_INVALID;
}

bool IsDriver(const Device& device, const char* name)
{
    return std::strcmp(device.m_Caps.m_Driver, name) == 0;
}

void MapRing(Device& device)
{
    device.m_RingMapped = static_cast<u8*>(SDL_MapGPUTransferBuffer(device.m_Native, device.m_Ring, true));
    device.m_RingOffset = 0;
}

void UnmapRing(Device& device)
{
    if (device.m_RingMapped != nullptr)
    {
        SDL_UnmapGPUTransferBuffer(device.m_Native, device.m_Ring);
        device.m_RingMapped = nullptr;
    }
}
}  // namespace

bool CreateDevice(Device& device, const DeviceDesc& desc)
{
    device = Device{};
    // Vulkan needs the video subsystem for its loader even when no window is ever created.
    if (!SDL_WasInit(SDL_INIT_VIDEO))
    {
        if (!SDL_InitSubSystem(SDL_INIT_VIDEO))
        {
            CORE_LOG_ERROR("render: SDL video init failed: %s", SDL_GetError());
            return false;
        }
        device.m_OwnsVideoSubsystem = true;
    }
    device.m_Native = SDL_CreateGPUDevice
    (
        SDL_GPU_SHADERFORMAT_SPIRV | SDL_GPU_SHADERFORMAT_DXIL,
        desc.m_Debug,
        desc.m_PreferredDriver
    );
    if (device.m_Native == nullptr)
    {
        CORE_LOG_ERROR
        (
            "render: no GPU device (%s): %s",
            desc.m_PreferredDriver ? desc.m_PreferredDriver : "any",
            SDL_GetError()
        );
        if (device.m_OwnsVideoSubsystem)
        {
            SDL_QuitSubSystem(SDL_INIT_VIDEO);
        }
        return false;
    }
    const char* driver = SDL_GetGPUDeviceDriver(device.m_Native);
    SDL_strlcpy(device.m_Caps.m_Driver, driver ? driver : "?", sizeof device.m_Caps.m_Driver);
    const SDL_GPUShaderFormat formats = SDL_GetGPUShaderFormats(device.m_Native);
    device.m_Caps.m_ShaderSpirv = (formats & SDL_GPU_SHADERFORMAT_SPIRV) != 0;
    device.m_Caps.m_ShaderDxil = (formats & SDL_GPU_SHADERFORMAT_DXIL) != 0;
    constexpr SDL_GPUTextureUsageFlags COLOR_USAGE = SDL_GPU_TEXTUREUSAGE_COLOR_TARGET | SDL_GPU_TEXTUREUSAGE_SAMPLER;
    device.m_Caps.m_ColorRgba8 = SDL_GPUTextureSupportsFormat
    (
        device.m_Native,
        SDL_GPU_TEXTUREFORMAT_R8G8B8A8_UNORM,
        SDL_GPU_TEXTURETYPE_2D,
        COLOR_USAGE
    );
    device.m_Caps.m_DepthD32F = SDL_GPUTextureSupportsFormat
    (
        device.m_Native,
        SDL_GPU_TEXTUREFORMAT_D32_FLOAT,
        SDL_GPU_TEXTURETYPE_2D,
        SDL_GPU_TEXTUREUSAGE_DEPTH_STENCIL_TARGET
    );
    device.m_Caps.m_ColorRgba32F = SDL_GPUTextureSupportsFormat
    (
        device.m_Native,
        SDL_GPU_TEXTUREFORMAT_R32G32B32A32_FLOAT,
        SDL_GPU_TEXTURETYPE_2D,
        SDL_GPU_TEXTUREUSAGE_COLOR_TARGET
    );
    device.m_Caps.m_ColorRgba16F = SDL_GPUTextureSupportsFormat
    (
        device.m_Native,
        SDL_GPU_TEXTUREFORMAT_R16G16B16A16_FLOAT,
        SDL_GPU_TEXTURETYPE_2D,
        COLOR_USAGE
    );
    device.m_Buffers = core::CreateHandlePool<BufferRes>(MAX_BUFFERS);
    device.m_Textures = core::CreateHandlePool<TextureRes>(MAX_TEXTURES);
    device.m_Shaders = core::CreateHandlePool<ShaderRes>(MAX_SHADERS);
    device.m_Pipelines = core::CreateHandlePool<PipelineRes>(MAX_PIPELINES);
    device.m_ComputePipelines = core::CreateHandlePool<ComputePipelineRes>(MAX_COMPUTE_PIPELINES);
    const SDL_GPUTransferBufferCreateInfo ringInfo = { .usage = SDL_GPU_TRANSFERBUFFERUSAGE_UPLOAD,
                                                       .size = UPLOAD_RING_BYTES,
                                                       .props = 0 };
    device.m_Ring = SDL_CreateGPUTransferBuffer(device.m_Native, &ringInfo);
    if (device.m_Ring == nullptr)
    {
        CORE_LOG_ERROR("render: upload ring creation failed: %s", SDL_GetError());
        DestroyDevice(device);
        return false;
    }
    CORE_LOG_INFO
    (
        "render: GPU device on %s (rgba8 %d, d32f %d, rgba16f %d)",
        device.m_Caps.m_Driver,
        device.m_Caps.m_ColorRgba8,
        device.m_Caps.m_DepthD32F,
        device.m_Caps.m_ColorRgba16F
    );
    return true;
}

void DestroyDevice(Device& device)
{
    if (device.m_Native != nullptr)
    {
        SDL_WaitForGPUIdle(device.m_Native);
        UnmapRing(device);
        if (device.m_Command != nullptr)
        {
            SDL_CancelGPUCommandBuffer(device.m_Command);
        }
        if (device.m_Ring != nullptr)
        {
            SDL_ReleaseGPUTransferBuffer(device.m_Native, device.m_Ring);
        }
        for (u32 i = 0; i < device.m_Pipelines.m_Capacity; ++i)
        {
            if (device.m_Pipelines.m_InUse[i])
            {
                SDL_ReleaseGPUGraphicsPipeline(device.m_Native, device.m_Pipelines.m_Items[i].m_Native);
            }
        }
        for (u32 i = 0; i < device.m_ComputePipelines.m_Capacity; ++i)
        {
            if (device.m_ComputePipelines.m_InUse[i])
            {
                SDL_ReleaseGPUComputePipeline(device.m_Native, device.m_ComputePipelines.m_Items[i].m_Native);
            }
        }
        for (u32 i = 0; i < device.m_Shaders.m_Capacity; ++i)
        {
            if (device.m_Shaders.m_InUse[i])
            {
                SDL_ReleaseGPUShader(device.m_Native, device.m_Shaders.m_Items[i].m_Native);
            }
        }
        for (u32 i = 0; i < device.m_Textures.m_Capacity; ++i)
        {
            if (device.m_Textures.m_InUse[i])
            {
                SDL_ReleaseGPUSampler(device.m_Native, device.m_Textures.m_Items[i].m_Sampler);
                SDL_ReleaseGPUTexture(device.m_Native, device.m_Textures.m_Items[i].m_Native);
            }
        }
        for (u32 i = 0; i < device.m_Buffers.m_Capacity; ++i)
        {
            if (device.m_Buffers.m_InUse[i])
            {
                SDL_ReleaseGPUBuffer(device.m_Native, device.m_Buffers.m_Items[i].m_Native);
            }
        }
        SDL_DestroyGPUDevice(device.m_Native);
    }
    core::DestroyHandlePool(device.m_Buffers);
    core::DestroyHandlePool(device.m_Textures);
    core::DestroyHandlePool(device.m_Shaders);
    core::DestroyHandlePool(device.m_Pipelines);
    core::DestroyHandlePool(device.m_ComputePipelines);
    const bool ownsVideo = device.m_OwnsVideoSubsystem;
    device = Device{};
    if (ownsVideo)
    {
        SDL_QuitSubSystem(SDL_INIT_VIDEO);
    }
}

// ------------------------------------------------------------------------------------------------ resources
BufferHandle CreateBuffer(Device& device, const BufferDesc& desc)
{
    SDL_GPUBufferUsageFlags usage = 0;
    usage |= (desc.m_Usage & BUFFER_USAGE_VERTEX) ? SDL_GPU_BUFFERUSAGE_VERTEX : 0;
    usage |= (desc.m_Usage & BUFFER_USAGE_INDEX) ? SDL_GPU_BUFFERUSAGE_INDEX : 0;
    usage |= (desc.m_Usage & BUFFER_USAGE_STORAGE_READ) ? SDL_GPU_BUFFERUSAGE_GRAPHICS_STORAGE_READ : 0;
    usage |= (desc.m_Usage & BUFFER_USAGE_COMPUTE_READ) ? SDL_GPU_BUFFERUSAGE_COMPUTE_STORAGE_READ : 0;
    usage |= (desc.m_Usage & BUFFER_USAGE_COMPUTE_WRITE) ? SDL_GPU_BUFFERUSAGE_COMPUTE_STORAGE_WRITE : 0;
    usage |= (desc.m_Usage & BUFFER_USAGE_INDIRECT) ? SDL_GPU_BUFFERUSAGE_INDIRECT : 0;
    const SDL_PropertiesID props = SDL_CreateProperties();
    SDL_SetStringProperty(props, SDL_PROP_GPU_BUFFER_CREATE_NAME_STRING, desc.m_DebugName);
    const SDL_GPUBufferCreateInfo info = { .usage = usage, .size = desc.m_Size, .props = props };
    SDL_GPUBuffer* native = SDL_CreateGPUBuffer(device.m_Native, &info);
    SDL_DestroyProperties(props);
    if (native == nullptr)
    {
        CORE_LOG_ERROR("render: buffer '%s' (%u bytes) failed: %s", desc.m_DebugName, desc.m_Size, SDL_GetError());
        return {};
    }
    const BufferHandle handle = core::AllocateHandle
    (
        device.m_Buffers,
        BufferRes{ .m_Native = native, .m_Size = desc.m_Size, .m_Usage = desc.m_Usage }
    );
    if (core::IsInvalidHandle(handle))
    {
        SDL_ReleaseGPUBuffer(device.m_Native, native);
    }
    return handle;
}

void DestroyBuffer(Device& device, BufferHandle handle)
{
    if (const BufferRes* res = core::FindHandlePoolItem(device.m_Buffers, handle))
    {
        SDL_ReleaseGPUBuffer(device.m_Native, res->m_Native);
        core::FreeHandle(device.m_Buffers, handle);
    }
}

TextureHandle CreateTexture(Device& device, const TextureDesc& desc)
{
    const bool isDepth = desc.m_Format == TextureFormat::D32F;
    const SDL_PropertiesID props = SDL_CreateProperties();
    SDL_SetStringProperty(props, SDL_PROP_GPU_TEXTURE_CREATE_NAME_STRING, desc.m_DebugName);
    // 32-bit float targets are not filterable everywhere: colour target only.
    const SDL_GPUTextureUsageFlags colorUsage =
        desc.m_Format == TextureFormat::RGBA32F ? SDL_GPU_TEXTUREUSAGE_COLOR_TARGET
                                                : (SDL_GPU_TEXTUREUSAGE_COLOR_TARGET | SDL_GPU_TEXTUREUSAGE_SAMPLER);
    const bool isCube = desc.m_Kind == TextureKind::CUBE;
    const SDL_GPUTextureUsageFlags usage = desc.m_SampledOnly
                                               ? SDL_GPU_TEXTUREUSAGE_SAMPLER
                                               : (isDepth ? SDL_GPU_TEXTUREUSAGE_DEPTH_STENCIL_TARGET : colorUsage);
    const SDL_GPUTextureCreateInfo info = { .type = isCube ? SDL_GPU_TEXTURETYPE_CUBE : SDL_GPU_TEXTURETYPE_2D,
                                            .format = ToSdl(desc.m_Format),
                                            .usage = usage,
                                            .width = desc.m_Width,
                                            .height = desc.m_Height,
                                            .layer_count_or_depth = isCube ? 6u : 1u,
                                            .num_levels = std::max(1u, desc.m_MipLevels),
                                            .sample_count = SDL_GPU_SAMPLECOUNT_1,
                                            .props = props };
    SDL_GPUTexture* native = SDL_CreateGPUTexture(device.m_Native, &info);
    SDL_DestroyProperties(props);
    if (native == nullptr)
    {
        CORE_LOG_ERROR
        (
            "render: texture '%s' (%ux%u) failed: %s",
            desc.m_DebugName,
            desc.m_Width,
            desc.m_Height,
            SDL_GetError()
        );
        return {};
    }
    SDL_GPUSampler* sampler = nullptr;
    if (desc.m_Format == TextureFormat::RGBA8 || desc.m_SampledOnly)
    {
        // Model images wrap (glTF default), environment and lookup tables clamp; all filter linearly, including between mips.
        const bool repeat = desc.m_Format == TextureFormat::RGBA8 && !isCube;
        const SDL_GPUSamplerAddressMode address =
            repeat ? SDL_GPU_SAMPLERADDRESSMODE_REPEAT : SDL_GPU_SAMPLERADDRESSMODE_CLAMP_TO_EDGE;
        SDL_GPUSamplerCreateInfo samplerInfo = {};
        samplerInfo.min_filter = SDL_GPU_FILTER_LINEAR;
        samplerInfo.mag_filter = SDL_GPU_FILTER_LINEAR;
        samplerInfo.mipmap_mode =
            desc.m_MipLevels > 1 ? SDL_GPU_SAMPLERMIPMAPMODE_LINEAR : SDL_GPU_SAMPLERMIPMAPMODE_NEAREST;
        samplerInfo.address_mode_u = address;
        samplerInfo.address_mode_v = address;
        samplerInfo.address_mode_w = address;
        samplerInfo.max_lod = 1000.0f;
        sampler = SDL_CreateGPUSampler(device.m_Native, &samplerInfo);
    }
    const TextureHandle handle = core::AllocateHandle
    (
        device.m_Textures,
        TextureRes{ .m_Native = native,
                    .m_Sampler = sampler,
                    .m_Width = desc.m_Width,
                    .m_Height = desc.m_Height,
                    .m_MipLevels = std::max(1u, desc.m_MipLevels),
                    .m_Format = desc.m_Format,
                    .m_Kind = desc.m_Kind }
    );
    if (core::IsInvalidHandle(handle))
    {
        SDL_ReleaseGPUSampler(device.m_Native, sampler);
        SDL_ReleaseGPUTexture(device.m_Native, native);
    }
    return handle;
}

void DestroyTexture(Device& device, TextureHandle handle)
{
    if (const TextureRes* res = core::FindHandlePoolItem(device.m_Textures, handle))
    {
        SDL_ReleaseGPUSampler(device.m_Native, res->m_Sampler);
        SDL_ReleaseGPUTexture(device.m_Native, res->m_Native);
        core::FreeHandle(device.m_Textures, handle);
    }
}

ShaderHandle CreateShader(Device& device, const ShaderDesc& desc)
{
    const bool useSpirv = IsDriver(device, "vulkan");
    const u8* code = useSpirv ? desc.m_Spirv : desc.m_Dxil;
    const u32 size = useSpirv ? desc.m_SpirvSize : desc.m_DxilSize;
    if (code == nullptr || size == 0)
    {
        CORE_LOG_ERROR
        (
            "render: shader '%s' has no %s blob for the %s backend",
            desc.m_DebugName,
            useSpirv ? "SPIR-V" : "DXIL",
            device.m_Caps.m_Driver
        );
        return {};
    }
    const SDL_GPUShaderCreateInfo info = { .code_size = size,
                                           .code = code,
                                           .entrypoint = desc.m_Entry,
                                           .format = useSpirv ? SDL_GPU_SHADERFORMAT_SPIRV : SDL_GPU_SHADERFORMAT_DXIL,
                                           .stage = desc.m_Stage == ShaderStage::VERTEX ? SDL_GPU_SHADERSTAGE_VERTEX
                                                                                        : SDL_GPU_SHADERSTAGE_FRAGMENT,
                                           .num_samplers = desc.m_Samplers,
                                           .num_storage_textures = 0,
                                           .num_storage_buffers = desc.m_StorageBuffers,
                                           .num_uniform_buffers = desc.m_UniformBuffers,
                                           .props = 0 };
    SDL_GPUShader* native = SDL_CreateGPUShader(device.m_Native, &info);
    if (native == nullptr)
    {
        CORE_LOG_ERROR("render: shader '%s' failed: %s", desc.m_DebugName, SDL_GetError());
        return {};
    }
    const ShaderHandle handle =
        core::AllocateHandle(device.m_Shaders, ShaderRes{ .m_Native = native, .m_Stage = desc.m_Stage });
    if (core::IsInvalidHandle(handle))
    {
        SDL_ReleaseGPUShader(device.m_Native, native);
    }
    return handle;
}

void DestroyShader(Device& device, ShaderHandle handle)
{
    if (const ShaderRes* res = core::FindHandlePoolItem(device.m_Shaders, handle))
    {
        SDL_ReleaseGPUShader(device.m_Native, res->m_Native);
        core::FreeHandle(device.m_Shaders, handle);
    }
}

PipelineHandle CreatePipeline(Device& device, const PipelineDesc& desc)
{
    const ShaderRes* vertex = core::FindHandlePoolItem(device.m_Shaders, desc.m_Vertex);
    const ShaderRes* fragment = core::FindHandlePoolItem(device.m_Shaders, desc.m_Fragment);
    if (vertex == nullptr || fragment == nullptr)
    {
        CORE_LOG_ERROR("render: pipeline '%s' needs valid shaders", desc.m_DebugName);
        return {};
    }
    SDL_GPUVertexBufferDescription slots[MAX_VERTEX_SLOTS] = {};
    for (u32 i = 0; i < desc.m_SlotCount; ++i)
    {
        slots[i] = { .slot = i,
                     .pitch = desc.m_Slots[i].m_Pitch,
                     .input_rate = desc.m_Slots[i].m_PerInstance ? SDL_GPU_VERTEXINPUTRATE_INSTANCE
                                                                 : SDL_GPU_VERTEXINPUTRATE_VERTEX,
                     .instance_step_rate = 0 };
    }
    SDL_GPUVertexAttribute attributes[MAX_VERTEX_ATTRIBUTES] = {};
    for (u32 i = 0; i < desc.m_AttributeCount; ++i)
    {
        attributes[i] = { .location = desc.m_Attributes[i].m_Location,
                          .buffer_slot = desc.m_Attributes[i].m_Slot,
                          .format = ToSdl(desc.m_Attributes[i].m_Format),
                          .offset = desc.m_Attributes[i].m_Offset };
    }
    SDL_GPUColorTargetDescription color = {};
    color.format = ToSdl(desc.m_ColorFormat);
    color.blend_state.color_write_mask =
        SDL_GPU_COLORCOMPONENT_R | SDL_GPU_COLORCOMPONENT_G | SDL_GPU_COLORCOMPONENT_B | SDL_GPU_COLORCOMPONENT_A;
    SDL_GPUGraphicsPipelineCreateInfo info = {};
    info.vertex_shader = vertex->m_Native;
    info.fragment_shader = fragment->m_Native;
    info.vertex_input_state = { .vertex_buffer_descriptions = slots,
                                .num_vertex_buffers = desc.m_SlotCount,
                                .vertex_attributes = attributes,
                                .num_vertex_attributes = desc.m_AttributeCount };
    info.primitive_type = SDL_GPU_PRIMITIVETYPE_TRIANGLELIST;
    info.rasterizer_state.fill_mode = SDL_GPU_FILLMODE_FILL;
    info.rasterizer_state.cull_mode = desc.m_CullBack ? SDL_GPU_CULLMODE_BACK : SDL_GPU_CULLMODE_NONE;
    info.rasterizer_state.front_face = SDL_GPU_FRONTFACE_COUNTER_CLOCKWISE;
    info.rasterizer_state.enable_depth_clip = true;
    info.multisample_state.sample_count = SDL_GPU_SAMPLECOUNT_1;
    info.depth_stencil_state.compare_op = SDL_GPU_COMPAREOP_LESS;
    info.depth_stencil_state.enable_depth_test = desc.m_DepthTest;
    info.depth_stencil_state.enable_depth_write = desc.m_DepthWrite;
    info.target_info.color_target_descriptions = &color;
    info.target_info.num_color_targets = 1;
    info.target_info.depth_stencil_format = ToSdl(desc.m_DepthFormat);
    info.target_info.has_depth_stencil_target = desc.m_DepthFormat != TextureFormat::NONE;
    SDL_GPUGraphicsPipeline* native = SDL_CreateGPUGraphicsPipeline(device.m_Native, &info);
    if (native == nullptr)
    {
        CORE_LOG_ERROR("render: pipeline '%s' failed: %s", desc.m_DebugName, SDL_GetError());
        return {};
    }
    const PipelineHandle handle = core::AllocateHandle(device.m_Pipelines, PipelineRes{ .m_Native = native });
    if (core::IsInvalidHandle(handle))
    {
        SDL_ReleaseGPUGraphicsPipeline(device.m_Native, native);
    }
    return handle;
}

void DestroyPipeline(Device& device, PipelineHandle handle)
{
    if (const PipelineRes* res = core::FindHandlePoolItem(device.m_Pipelines, handle))
    {
        SDL_ReleaseGPUGraphicsPipeline(device.m_Native, res->m_Native);
        core::FreeHandle(device.m_Pipelines, handle);
    }
}

ComputePipelineHandle CreateComputePipeline(Device& device, const ComputePipelineDesc& desc)
{
    const bool useSpirv = IsDriver(device, "vulkan");
    const u8* code = useSpirv ? desc.m_Spirv : desc.m_Dxil;
    const u32 size = useSpirv ? desc.m_SpirvSize : desc.m_DxilSize;
    if (code == nullptr || size == 0)
    {
        CORE_LOG_ERROR
        (
            "render: compute pipeline '%s' has no blob for the %s backend",
            desc.m_DebugName,
            device.m_Caps.m_Driver
        );
        return {};
    }
    SDL_GPUComputePipelineCreateInfo info = {};
    info.code_size = size;
    info.code = code;
    info.entrypoint = desc.m_Entry;
    info.format = useSpirv ? SDL_GPU_SHADERFORMAT_SPIRV : SDL_GPU_SHADERFORMAT_DXIL;
    info.num_readonly_storage_buffers = desc.m_ReadOnlyStorageBuffers;
    info.num_readwrite_storage_buffers = desc.m_ReadWriteStorageBuffers;
    info.num_uniform_buffers = desc.m_UniformBuffers;
    info.threadcount_x = desc.m_ThreadsX;
    info.threadcount_y = desc.m_ThreadsY;
    info.threadcount_z = desc.m_ThreadsZ;
    SDL_GPUComputePipeline* native = SDL_CreateGPUComputePipeline(device.m_Native, &info);
    if (native == nullptr)
    {
        CORE_LOG_ERROR("render: compute pipeline '%s' failed: %s", desc.m_DebugName, SDL_GetError());
        return {};
    }
    const ComputePipelineHandle handle =
        core::AllocateHandle(device.m_ComputePipelines, ComputePipelineRes{ .m_Native = native });
    if (core::IsInvalidHandle(handle))
    {
        SDL_ReleaseGPUComputePipeline(device.m_Native, native);
    }
    return handle;
}

void DestroyComputePipeline(Device& device, ComputePipelineHandle handle)
{
    if (const ComputePipelineRes* res = core::FindHandlePoolItem(device.m_ComputePipelines, handle))
    {
        SDL_ReleaseGPUComputePipeline(device.m_Native, res->m_Native);
        core::FreeHandle(device.m_ComputePipelines, handle);
    }
}

SDL_GPUComputePipeline* GetNative(const Device& device, ComputePipelineHandle handle)
{
    const ComputePipelineRes* res = core::FindHandlePoolItem(device.m_ComputePipelines, handle);
    return res ? res->m_Native : nullptr;
}

void QueueBufferReadback(Device& device, BufferHandle source, u32 size, std::vector<u8>* out)
{
    device.m_BufferReadbacks.push_back({ source, size, out });
}

SDL_GPUBuffer* GetNative(const Device& device, BufferHandle handle)
{
    const BufferRes* res = core::FindHandlePoolItem(device.m_Buffers, handle);
    return res ? res->m_Native : nullptr;
}

SDL_GPUTexture* GetNative(const Device& device, TextureHandle handle)
{
    const TextureRes* res = core::FindHandlePoolItem(device.m_Textures, handle);
    return res ? res->m_Native : nullptr;
}

SDL_GPUGraphicsPipeline* GetNative(const Device& device, PipelineHandle handle)
{
    const PipelineRes* res = core::FindHandlePoolItem(device.m_Pipelines, handle);
    return res ? res->m_Native : nullptr;
}

// ------------------------------------------------------------------------------------------------ frame
bool BeginFrame(Device& device)
{
    PROFILE_ZONE("render::BeginFrame");
    device.m_Command = SDL_AcquireGPUCommandBuffer(device.m_Native);
    if (device.m_Command == nullptr)
    {
        CORE_LOG_ERROR("render: no command buffer: %s", SDL_GetError());
        return false;
    }
    device.m_PendingCopies.clear();
    device.m_BytesUploadedThisFrame = 0;
    device.m_RingFlushesThisFrame = 0;
    MapRing(device);
    return device.m_RingMapped != nullptr;
}

void FlushUploads(Device& device)
{
    PROFILE_ZONE("render::FlushUploads");
    if (device.m_PendingCopies.empty())
    {
        return;
    }
    UnmapRing(device);
    SDL_GPUCopyPass* pass = SDL_BeginGPUCopyPass(device.m_Command);
    for (const UploadCopy& copy : device.m_PendingCopies)
    {
        if (!core::IsInvalidHandle(copy.m_DestinationTexture))
        {
            const SDL_GPUTextureTransferInfo textureSource = { .transfer_buffer = device.m_Ring,
                                                               .offset = copy.m_SourceOffset,
                                                               .pixels_per_row = copy.m_TextureWidth,
                                                               .rows_per_layer = copy.m_TextureHeight };
            SDL_GPUTextureRegion textureDestination = {};
            textureDestination.texture = GetNative(device, copy.m_DestinationTexture);
            textureDestination.mip_level = copy.m_TextureMip;
            textureDestination.layer = copy.m_TextureLayer;
            textureDestination.w = copy.m_TextureWidth;
            textureDestination.h = copy.m_TextureHeight;
            textureDestination.d = 1;
            SDL_UploadToGPUTexture(pass, &textureSource, &textureDestination, false);
            continue;
        }
        const SDL_GPUTransferBufferLocation source = { .transfer_buffer = device.m_Ring,
                                                       .offset = copy.m_SourceOffset };
        const SDL_GPUBufferRegion destination = { .buffer = GetNative(device, copy.m_Destination),
                                                  .offset = copy.m_DestinationOffset,
                                                  .size = copy.m_Size };
        SDL_UploadToGPUBuffer(pass, &source, &destination, false);
    }
    SDL_EndGPUCopyPass(pass);
    device.m_PendingCopies.clear();
    ++device.m_RingFlushesThisFrame;
    MapRing(device);
}

void* BeginUploadToBuffer(Device& device, BufferHandle destination, u32 offset, u32 size)
{
    if (size > UPLOAD_RING_BYTES)
    {
        return nullptr;
    }
    u32 start = (device.m_RingOffset + UPLOAD_ALIGNMENT - 1) & ~(UPLOAD_ALIGNMENT - 1);
    if (start + size > UPLOAD_RING_BYTES)
    {
        FlushUploads(device);  // the ring starts over (MapRing in FlushUploads resets the offset)
        start = 0;
    }
    UploadCopy copy;
    copy.m_SourceOffset = start;
    copy.m_Destination = destination;
    copy.m_DestinationOffset = offset;
    copy.m_Size = size;
    device.m_PendingCopies.push_back(copy);
    device.m_RingOffset = start + size;
    device.m_BytesUploadedThisFrame += size;
    return device.m_RingMapped + start;
}

bool UploadToTexture(Device& device, TextureHandle destination, const u8* rgba, u32 width, u32 height)
{
    const u32 size = width * height * 4;
    if (size > UPLOAD_RING_BYTES || core::IsInvalidHandle(destination))
    {
        return false;
    }
    u32 start = (device.m_RingOffset + UPLOAD_ALIGNMENT - 1) & ~(UPLOAD_ALIGNMENT - 1);
    if (start + size > UPLOAD_RING_BYTES)
    {
        FlushUploads(device);
        start = 0;
    }
    std::memcpy(device.m_RingMapped + start, rgba, size);
    UploadCopy copy;
    copy.m_SourceOffset = start;
    copy.m_Size = size;
    copy.m_DestinationTexture = destination;
    copy.m_TextureWidth = width;
    copy.m_TextureHeight = height;
    device.m_PendingCopies.push_back(copy);
    device.m_RingOffset = start + size;
    device.m_BytesUploadedThisFrame += size;
    return true;
}

bool UploadToTextureLevel(
    Device& device,
    TextureHandle destination,
    const void* pixels,
    u32 bytes,
    u32 width,
    u32 height,
    u32 mip,
    u32 layer
)
{
    if (bytes > UPLOAD_RING_BYTES || core::IsInvalidHandle(destination))
    {
        return false;
    }
    u32 start = (device.m_RingOffset + UPLOAD_ALIGNMENT - 1) & ~(UPLOAD_ALIGNMENT - 1);
    if (start + bytes > UPLOAD_RING_BYTES)
    {
        FlushUploads(device);
        start = 0;
    }
    std::memcpy(device.m_RingMapped + start, pixels, bytes);
    UploadCopy copy;
    copy.m_SourceOffset = start;
    copy.m_Size = bytes;
    copy.m_DestinationTexture = destination;
    copy.m_TextureWidth = width;
    copy.m_TextureHeight = height;
    copy.m_TextureMip = mip;
    copy.m_TextureLayer = layer;
    device.m_PendingCopies.push_back(copy);
    device.m_RingOffset = start + bytes;
    device.m_BytesUploadedThisFrame += bytes;
    return true;
}

bool UploadToBuffer(Device& device, BufferHandle destination, u32 offset, const void* data, u32 size)
{
    u32 done = 0;
    while (done < size)
    {
        const u32 chunk = std::min(size - done, UPLOAD_RING_BYTES);
        void* target = BeginUploadToBuffer(device, destination, offset + done, chunk);
        if (target == nullptr)
        {
            return false;
        }
        std::memcpy(target, static_cast<const u8*>(data) + done, chunk);
        done += chunk;
    }
    return true;
}

bool EndFrame(Device& device, TextureHandle readTexture, std::vector<u8>* colorReadback)
{
    PROFILE_ZONE("render::EndFrame");
    FlushUploads(device);
    UnmapRing(device);
    SDL_GPUTransferBuffer* download = nullptr;
    const TextureRes* read = colorReadback ? core::FindHandlePoolItem(device.m_Textures, readTexture) : nullptr;
    u32 downloadBytes = 0;
    if (read != nullptr)
    {
        downloadBytes = read->m_Width * read->m_Height * (read->m_Format == TextureFormat::RGBA32F ? 16u : 4u);
        const SDL_GPUTransferBufferCreateInfo info = { .usage = SDL_GPU_TRANSFERBUFFERUSAGE_DOWNLOAD,
                                                       .size = downloadBytes,
                                                       .props = 0 };
        download = SDL_CreateGPUTransferBuffer(device.m_Native, &info);
        SDL_GPUCopyPass* pass = SDL_BeginGPUCopyPass(device.m_Command);
        SDL_GPUTextureRegion region = {};
        region.texture = read->m_Native;
        region.w = read->m_Width;
        region.h = read->m_Height;
        region.d = 1;
        const SDL_GPUTextureTransferInfo destination = { .transfer_buffer = download,
                                                         .offset = 0,
                                                         .pixels_per_row = read->m_Width,
                                                         .rows_per_layer = read->m_Height };
        SDL_DownloadFromGPUTexture(pass, &region, &destination);
        SDL_EndGPUCopyPass(pass);
    }
    // Queued buffer readbacks: one download transfer buffer each, copied in one copy pass.
    std::vector<SDL_GPUTransferBuffer*> bufferDownloads;
    if (!device.m_BufferReadbacks.empty())
    {
        SDL_GPUCopyPass* pass = SDL_BeginGPUCopyPass(device.m_Command);
        for (const BufferReadback& r : device.m_BufferReadbacks)
        {
            const SDL_GPUTransferBufferCreateInfo info = { .usage = SDL_GPU_TRANSFERBUFFERUSAGE_DOWNLOAD,
                                                           .size = r.m_Size,
                                                           .props = 0 };
            SDL_GPUTransferBuffer* transfer = SDL_CreateGPUTransferBuffer(device.m_Native, &info);
            bufferDownloads.push_back(transfer);
            const SDL_GPUBufferRegion source = { .buffer = GetNative(device, r.m_Source),
                                                 .offset = 0,
                                                 .size = r.m_Size };
            const SDL_GPUTransferBufferLocation destination = { .transfer_buffer = transfer, .offset = 0 };
            SDL_DownloadFromGPUBuffer(pass, &source, &destination);
        }
        SDL_EndGPUCopyPass(pass);
    }
    SDL_GPUFence* fence = SDL_SubmitGPUCommandBufferAndAcquireFence(device.m_Command);
    device.m_Command = nullptr;
    bool ok = fence != nullptr;
    if (ok)
    {
        ok = SDL_WaitForGPUFences(device.m_Native, true, &fence, 1);
        SDL_ReleaseGPUFence(device.m_Native, fence);
    }
    for (size_t i = 0; i < bufferDownloads.size(); ++i)
    {
        const BufferReadback& r = device.m_BufferReadbacks[i];
        if (ok && r.m_Out != nullptr)
        {
            const void* mapped = SDL_MapGPUTransferBuffer(device.m_Native, bufferDownloads[i], false);
            if (mapped != nullptr)
            {
                r.m_Out->assign(static_cast<const u8*>(mapped), static_cast<const u8*>(mapped) + r.m_Size);
                SDL_UnmapGPUTransferBuffer(device.m_Native, bufferDownloads[i]);
            }
        }
        SDL_ReleaseGPUTransferBuffer(device.m_Native, bufferDownloads[i]);
    }
    device.m_BufferReadbacks.clear();
    if (download != nullptr)
    {
        if (ok)
        {
            const void* mapped = SDL_MapGPUTransferBuffer(device.m_Native, download, false);
            if (mapped != nullptr)
            {
                colorReadback->assign(static_cast<const u8*>(mapped), static_cast<const u8*>(mapped) + downloadBytes);
                SDL_UnmapGPUTransferBuffer(device.m_Native, download);
            }
            else
            {
                ok = false;
            }
        }
        SDL_ReleaseGPUTransferBuffer(device.m_Native, download);
    }
    if (!ok)
    {
        CORE_LOG_ERROR("render: frame submit failed: %s", SDL_GetError());
    }
    return ok;
}
}  // namespace render
