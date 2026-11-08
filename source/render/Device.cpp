// source/render/Device.cpp
// SDL GPU device wrapper: handle pools, capability probe, upload ring, frame submit and readback.
#include "Device.h"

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
        case TextureFormat::R32F:
            return SDL_GPU_TEXTUREFORMAT_R32_FLOAT;
        case TextureFormat::BC7:
            return SDL_GPU_TEXTUREFORMAT_BC7_RGBA_UNORM;
        case TextureFormat::BC7_SRGB:
            return SDL_GPU_TEXTUREFORMAT_BC7_RGBA_UNORM_SRGB;
        case TextureFormat::BC5:
            return SDL_GPU_TEXTUREFORMAT_BC5_RG_UNORM;
        case TextureFormat::BC4:
            return SDL_GPU_TEXTUREFORMAT_BC4_R_UNORM;
        case TextureFormat::ASTC_4X4:
            return SDL_GPU_TEXTUREFORMAT_ASTC_4x4_UNORM;
        case TextureFormat::ASTC_4X4_SRGB:
            return SDL_GPU_TEXTUREFORMAT_ASTC_4x4_UNORM_SRGB;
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
        case VertexFormat::FLOAT4:
            return SDL_GPU_VERTEXELEMENTFORMAT_FLOAT4;
        case VertexFormat::UINT1:
            return SDL_GPU_VERTEXELEMENTFORMAT_UINT;
    }
    return SDL_GPU_VERTEXELEMENTFORMAT_INVALID;
}

bool IsDriver(const Device& device, const char* name)
{
    return std::strcmp(device.m_Capabilities.m_Driver, name) == 0;
}

void MapRing(Device& device)
{
    device.m_UploadRingMemory = static_cast<u8*>(SDL_MapGPUTransferBuffer(device.m_Native, device.m_UploadRing, true));
    device.m_RingOffset = 0;
}

void UnmapRing(Device& device)
{
    if (device.m_UploadRingMemory != nullptr)
    {
        SDL_UnmapGPUTransferBuffer(device.m_Native, device.m_UploadRing);
        device.m_UploadRingMemory = nullptr;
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
        desc.m_IsDebugMode,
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
    SDL_strlcpy(device.m_Capabilities.m_Driver, driver ? driver : "?", sizeof device.m_Capabilities.m_Driver);
    const SDL_GPUShaderFormat formats = SDL_GetGPUShaderFormats(device.m_Native);
    device.m_Capabilities.m_SupportsSpirv = (formats & SDL_GPU_SHADERFORMAT_SPIRV) != 0;
    device.m_Capabilities.m_SupportsDxil = (formats & SDL_GPU_SHADERFORMAT_DXIL) != 0;
    constexpr SDL_GPUTextureUsageFlags COLOR_USAGE = SDL_GPU_TEXTUREUSAGE_COLOR_TARGET | SDL_GPU_TEXTUREUSAGE_SAMPLER;
    device.m_Capabilities.m_SupportsRgba8Color = SDL_GPUTextureSupportsFormat
    (
        device.m_Native,
        SDL_GPU_TEXTUREFORMAT_R8G8B8A8_UNORM,
        SDL_GPU_TEXTURETYPE_2D,
        COLOR_USAGE
    );
    device.m_Capabilities.m_SupportsD32FDepth = SDL_GPUTextureSupportsFormat
    (
        device.m_Native,
        SDL_GPU_TEXTUREFORMAT_D32_FLOAT,
        SDL_GPU_TEXTURETYPE_2D,
        SDL_GPU_TEXTUREUSAGE_DEPTH_STENCIL_TARGET
    );
    device.m_Capabilities.m_SupportsRgba32FColor = SDL_GPUTextureSupportsFormat
    (
        device.m_Native,
        SDL_GPU_TEXTUREFORMAT_R32G32B32A32_FLOAT,
        SDL_GPU_TEXTURETYPE_2D,
        SDL_GPU_TEXTUREUSAGE_COLOR_TARGET
    );
    device.m_Capabilities.m_SupportsRgba16FColor = SDL_GPUTextureSupportsFormat
    (
        device.m_Native,
        SDL_GPU_TEXTUREFORMAT_R16G16B16A16_FLOAT,
        SDL_GPU_TEXTURETYPE_2D,
        COLOR_USAGE
    );
    // Compressed texture formats (sampled 2D). This is the whole probe: ChooseTextureFormat reads only these flags.
    const auto supportsSampled = [&](SDL_GPUTextureFormat format)
    {
        return SDL_GPUTextureSupportsFormat(device.m_Native, format, SDL_GPU_TEXTURETYPE_2D, SDL_GPU_TEXTUREUSAGE_SAMPLER);
    };
    device.m_Capabilities.m_SupportsBc7 = supportsSampled(SDL_GPU_TEXTUREFORMAT_BC7_RGBA_UNORM) &&
                                          supportsSampled(SDL_GPU_TEXTUREFORMAT_BC7_RGBA_UNORM_SRGB);
    device.m_Capabilities.m_SupportsBc5 = supportsSampled(SDL_GPU_TEXTUREFORMAT_BC5_RG_UNORM);
    device.m_Capabilities.m_SupportsBc4 = supportsSampled(SDL_GPU_TEXTUREFORMAT_BC4_R_UNORM);
    device.m_Capabilities.m_SupportsAstc4x4 = supportsSampled(SDL_GPU_TEXTUREFORMAT_ASTC_4x4_UNORM) &&
                                              supportsSampled(SDL_GPU_TEXTUREFORMAT_ASTC_4x4_UNORM_SRGB);
    device.m_Buffers = core::CreateHandlePool<BufferResource>(MAX_BUFFERS);
    device.m_Textures = core::CreateHandlePool<TextureResource>(MAX_TEXTURES);
    device.m_Shaders = core::CreateHandlePool<ShaderResource>(MAX_SHADERS);
    device.m_GraphicsPipelines = core::CreateHandlePool<GraphicsPipelineResource>(MAX_GRAPHICS_PIPELINES);
    device.m_ComputePipelines = core::CreateHandlePool<ComputePipelineResource>(MAX_COMPUTE_PIPELINES);
    const SDL_GPUTransferBufferCreateInfo ringInfo = { .usage = SDL_GPU_TRANSFERBUFFERUSAGE_UPLOAD,
                                                       .size = UPLOAD_RING_BYTES,
                                                       .props = 0 };
    device.m_UploadRing = SDL_CreateGPUTransferBuffer(device.m_Native, &ringInfo);
    if (device.m_UploadRing == nullptr)
    {
        CORE_LOG_ERROR("render: upload ring creation failed: %s", SDL_GetError());
        DestroyDevice(device);
        return false;
    }
    CORE_LOG_INFO
    (
        "render: GPU device on %s (rgba8 %d, d32f %d, rgba16f %d)",
        device.m_Capabilities.m_Driver,
        device.m_Capabilities.m_SupportsRgba8Color,
        device.m_Capabilities.m_SupportsD32FDepth,
        device.m_Capabilities.m_SupportsRgba16FColor
    );
    return true;
}

void DestroyDevice(Device& device)
{
    if (device.m_Native != nullptr)
    {
        SDL_WaitForGPUIdle(device.m_Native);
        UnmapRing(device);
        if (device.m_CommandBuffer != nullptr)
        {
            SDL_CancelGPUCommandBuffer(device.m_CommandBuffer);
        }
        if (device.m_UploadRing != nullptr)
        {
            SDL_ReleaseGPUTransferBuffer(device.m_Native, device.m_UploadRing);
        }
        for (u32 i = 0; i < device.m_GraphicsPipelines.m_Capacity; ++i)
        {
            if (device.m_GraphicsPipelines.m_InUse[i])
            {
                SDL_ReleaseGPUGraphicsPipeline(device.m_Native, device.m_GraphicsPipelines.m_Items[i].m_Native);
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
    core::DestroyHandlePool(device.m_GraphicsPipelines);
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
    const SDL_PropertiesID properties = SDL_CreateProperties();
    SDL_SetStringProperty(properties, SDL_PROP_GPU_BUFFER_CREATE_NAME_STRING, desc.m_DebugName);
    const SDL_GPUBufferCreateInfo info = { .usage = usage, .size = desc.m_Size, .props = properties };
    SDL_GPUBuffer* native = SDL_CreateGPUBuffer(device.m_Native, &info);
    SDL_DestroyProperties(properties);
    if (native == nullptr)
    {
        CORE_LOG_ERROR("render: buffer '%s' (%u bytes) failed: %s", desc.m_DebugName, desc.m_Size, SDL_GetError());
        return {};
    }
    const BufferHandle handle = core::AllocateHandle
    (
        device.m_Buffers,
        BufferResource{ .m_Native = native, .m_Size = desc.m_Size, .m_Usage = desc.m_Usage }
    );
    if (core::IsInvalidHandle(handle))
    {
        SDL_ReleaseGPUBuffer(device.m_Native, native);
    }
    return handle;
}

void DestroyBuffer(Device& device, BufferHandle handle)
{
    if (const BufferResource* resource = core::FindHandlePoolItem(device.m_Buffers, handle))
    {
        SDL_ReleaseGPUBuffer(device.m_Native, resource->m_Native);
        core::FreeHandle(device.m_Buffers, handle);
    }
}

TextureHandle CreateTexture(Device& device, const TextureDesc& desc)
{
    const bool isDepth = desc.m_Format == TextureFormat::D32F;
    const SDL_PropertiesID properties = SDL_CreateProperties();
    SDL_SetStringProperty(properties, SDL_PROP_GPU_TEXTURE_CREATE_NAME_STRING, desc.m_DebugName);
    // 32-bit float targets are not filterable everywhere: colour target only.
    const SDL_GPUTextureUsageFlags colorUsage =
        desc.m_Format == TextureFormat::RGBA32F ? SDL_GPU_TEXTUREUSAGE_COLOR_TARGET
                                                : (SDL_GPU_TEXTUREUSAGE_COLOR_TARGET | SDL_GPU_TEXTUREUSAGE_SAMPLER);
    const bool isCube = desc.m_Type == TextureType::TEXTURE_CUBE;
    // Depth targets are sampled only when asked (shadow maps, Hi-Z build); the Hi-Z pyramid levels are compute storage textures.
    const SDL_GPUTextureUsageFlags depthUsage =
        SDL_GPU_TEXTUREUSAGE_DEPTH_STENCIL_TARGET | (desc.m_IsSampledDepth ? SDL_GPU_TEXTUREUSAGE_SAMPLER : 0);
    const SDL_GPUTextureUsageFlags computeWritableUsage =
        SDL_GPU_TEXTUREUSAGE_SAMPLER | SDL_GPU_TEXTUREUSAGE_COMPUTE_STORAGE_WRITE;
    SDL_GPUTextureUsageFlags usage = desc.m_IsSampledOnly ? SDL_GPU_TEXTUREUSAGE_SAMPLER : (isDepth ? depthUsage : colorUsage);
    if (desc.m_IsComputeWritable)
    {
        usage = computeWritableUsage;
    }
    const SDL_GPUTextureCreateInfo info = { .type = isCube ? SDL_GPU_TEXTURETYPE_CUBE : SDL_GPU_TEXTURETYPE_2D,
                                            .format = ToSdl(desc.m_Format),
                                            .usage = usage,
                                            .width = desc.m_Width,
                                            .height = desc.m_Height,
                                            .layer_count_or_depth = isCube ? 6u : 1u,
                                            .num_levels = std::max(1u, desc.m_MipLevels),
                                            .sample_count = SDL_GPU_SAMPLECOUNT_1,
                                            .props = properties };
    SDL_GPUTexture* native = SDL_CreateGPUTexture(device.m_Native, &info);
    SDL_DestroyProperties(properties);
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
    if ((isDepth && desc.m_IsSampledDepth) || desc.m_IsComputeWritable)
    {
        // Depth (shadow point taps, Hi-Z build) and compute-written float data (Hi-Z levels) are read with exact texel values:
        // nearest, clamped. The shadow filter is in the shader; not every GPU filters 32-bit float.
        SDL_GPUSamplerCreateInfo samplerInfo = {};
        samplerInfo.min_filter = SDL_GPU_FILTER_NEAREST;
        samplerInfo.mag_filter = SDL_GPU_FILTER_NEAREST;
        samplerInfo.mipmap_mode = SDL_GPU_SAMPLERMIPMAPMODE_NEAREST;
        samplerInfo.address_mode_u = SDL_GPU_SAMPLERADDRESSMODE_CLAMP_TO_EDGE;
        samplerInfo.address_mode_v = SDL_GPU_SAMPLERADDRESSMODE_CLAMP_TO_EDGE;
        samplerInfo.address_mode_w = SDL_GPU_SAMPLERADDRESSMODE_CLAMP_TO_EDGE;
        sampler = SDL_CreateGPUSampler(device.m_Native, &samplerInfo);
    }
    else if (desc.m_Format == TextureFormat::RGBA8 || desc.m_IsSampledOnly)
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
        TextureResource{ .m_Native = native,
                         .m_Sampler = sampler,
                         .m_Width = desc.m_Width,
                         .m_Height = desc.m_Height,
                         .m_MipLevels = std::max(1u, desc.m_MipLevels),
                         .m_Format = desc.m_Format,
                         .m_Type = desc.m_Type }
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
    if (const TextureResource* resource = core::FindHandlePoolItem(device.m_Textures, handle))
    {
        SDL_ReleaseGPUSampler(device.m_Native, resource->m_Sampler);
        SDL_ReleaseGPUTexture(device.m_Native, resource->m_Native);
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
            device.m_Capabilities.m_Driver
        );
        return {};
    }
    const SDL_GPUShaderCreateInfo info = { .code_size = size,
                                           .code = code,
                                           .entrypoint = desc.m_EntryPoint,
                                           .format = useSpirv ? SDL_GPU_SHADERFORMAT_SPIRV : SDL_GPU_SHADERFORMAT_DXIL,
                                           .stage = desc.m_Stage == ShaderStage::VERTEX ? SDL_GPU_SHADERSTAGE_VERTEX
                                                                                        : SDL_GPU_SHADERSTAGE_FRAGMENT,
                                           .num_samplers = desc.m_SamplerCount,
                                           .num_storage_textures = 0,
                                           .num_storage_buffers = desc.m_StorageBufferCount,
                                           .num_uniform_buffers = desc.m_UniformBufferCount,
                                           .props = 0 };
    SDL_GPUShader* native = SDL_CreateGPUShader(device.m_Native, &info);
    if (native == nullptr)
    {
        CORE_LOG_ERROR("render: shader '%s' failed: %s", desc.m_DebugName, SDL_GetError());
        return {};
    }
    const ShaderHandle handle =
        core::AllocateHandle(device.m_Shaders, ShaderResource{ .m_Native = native, .m_Stage = desc.m_Stage });
    if (core::IsInvalidHandle(handle))
    {
        SDL_ReleaseGPUShader(device.m_Native, native);
    }
    return handle;
}

void DestroyShader(Device& device, ShaderHandle handle)
{
    if (const ShaderResource* resource = core::FindHandlePoolItem(device.m_Shaders, handle))
    {
        SDL_ReleaseGPUShader(device.m_Native, resource->m_Native);
        core::FreeHandle(device.m_Shaders, handle);
    }
}

GraphicsPipelineHandle CreateGraphicsPipeline(Device& device, const GraphicsPipelineDesc& desc)
{
    const ShaderResource* vertex = core::FindHandlePoolItem(device.m_Shaders, desc.m_VertexShader);
    const ShaderResource* fragment = core::FindHandlePoolItem(device.m_Shaders, desc.m_FragmentShader);
    const bool isDepthOnly =
        desc.m_ColorFormat == TextureFormat::NONE;  // shadow maps: no colour target, fragment shader optional
    if (vertex == nullptr || (fragment == nullptr && !isDepthOnly))
    {
        CORE_LOG_ERROR("render: pipeline '%s' needs valid shaders", desc.m_DebugName);
        return {};
    }
    SDL_GPUVertexBufferDescription slots[MAX_VERTEX_SLOTS] = {};
    for (u32 i = 0; i < desc.m_SlotCount; ++i)
    {
        slots[i] = { .slot = i,
                     .pitch = desc.m_Slots[i].m_Stride,
                     .input_rate = desc.m_Slots[i].m_IsPerInstance ? SDL_GPU_VERTEXINPUTRATE_INSTANCE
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
    if (desc.m_IsBlendEnabled)
    {
        color.blend_state.enable_blend = true;
        color.blend_state.src_color_blendfactor = SDL_GPU_BLENDFACTOR_SRC_ALPHA;
        color.blend_state.dst_color_blendfactor = SDL_GPU_BLENDFACTOR_ONE_MINUS_SRC_ALPHA;
        color.blend_state.color_blend_op = SDL_GPU_BLENDOP_ADD;
        color.blend_state.src_alpha_blendfactor = SDL_GPU_BLENDFACTOR_ONE;
        color.blend_state.dst_alpha_blendfactor = SDL_GPU_BLENDFACTOR_ONE_MINUS_SRC_ALPHA;
        color.blend_state.alpha_blend_op = SDL_GPU_BLENDOP_ADD;
    }
    SDL_GPUGraphicsPipelineCreateInfo info = {};
    info.vertex_shader = vertex->m_Native;
    info.fragment_shader = fragment != nullptr ? fragment->m_Native : nullptr;
    info.vertex_input_state = { .vertex_buffer_descriptions = slots,
                                .num_vertex_buffers = desc.m_SlotCount,
                                .vertex_attributes = attributes,
                                .num_vertex_attributes = desc.m_AttributeCount };
    info.primitive_type = SDL_GPU_PRIMITIVETYPE_TRIANGLELIST;
    info.rasterizer_state.fill_mode = SDL_GPU_FILLMODE_FILL;
    info.rasterizer_state.cull_mode = desc.m_IsBackFaceCullingEnabled ? SDL_GPU_CULLMODE_BACK : SDL_GPU_CULLMODE_NONE;
    info.rasterizer_state.front_face = SDL_GPU_FRONTFACE_COUNTER_CLOCKWISE;
    info.rasterizer_state.enable_depth_clip = true;
    info.multisample_state.sample_count = SDL_GPU_SAMPLECOUNT_1;
    info.depth_stencil_state.compare_op = SDL_GPU_COMPAREOP_LESS;
    info.depth_stencil_state.enable_depth_test = desc.m_IsDepthTestEnabled;
    info.depth_stencil_state.enable_depth_write = desc.m_IsDepthWriteEnabled;
    info.target_info.color_target_descriptions = &color;
    info.target_info.num_color_targets = isDepthOnly ? 0 : 1;
    info.target_info.depth_stencil_format = ToSdl(desc.m_DepthFormat);
    info.target_info.has_depth_stencil_target = desc.m_DepthFormat != TextureFormat::NONE;
    SDL_GPUGraphicsPipeline* native = SDL_CreateGPUGraphicsPipeline(device.m_Native, &info);
    if (native == nullptr)
    {
        CORE_LOG_ERROR("render: pipeline '%s' failed: %s", desc.m_DebugName, SDL_GetError());
        return {};
    }
    const GraphicsPipelineHandle handle =
        core::AllocateHandle(device.m_GraphicsPipelines, GraphicsPipelineResource{ .m_Native = native });
    if (core::IsInvalidHandle(handle))
    {
        SDL_ReleaseGPUGraphicsPipeline(device.m_Native, native);
    }
    return handle;
}

void DestroyGraphicsPipeline(Device& device, GraphicsPipelineHandle handle)
{
    if (const GraphicsPipelineResource* resource = core::FindHandlePoolItem(device.m_GraphicsPipelines, handle))
    {
        SDL_ReleaseGPUGraphicsPipeline(device.m_Native, resource->m_Native);
        core::FreeHandle(device.m_GraphicsPipelines, handle);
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
            device.m_Capabilities.m_Driver
        );
        return {};
    }
    SDL_GPUComputePipelineCreateInfo info = {};
    info.code_size = size;
    info.code = code;
    info.entrypoint = desc.m_EntryPoint;
    info.format = useSpirv ? SDL_GPU_SHADERFORMAT_SPIRV : SDL_GPU_SHADERFORMAT_DXIL;
    info.num_readonly_storage_buffers = desc.m_ReadOnlyStorageBufferCount;
    info.num_readwrite_storage_buffers = desc.m_ReadWriteStorageBufferCount;
    info.num_samplers = desc.m_SamplerCount;
    info.num_readwrite_storage_textures = desc.m_ReadWriteStorageTextureCount;
    info.num_uniform_buffers = desc.m_UniformBufferCount;
    info.threadcount_x = desc.m_ThreadCountX;
    info.threadcount_y = desc.m_ThreadCountY;
    info.threadcount_z = desc.m_ThreadCountZ;
    SDL_GPUComputePipeline* native = SDL_CreateGPUComputePipeline(device.m_Native, &info);
    if (native == nullptr)
    {
        CORE_LOG_ERROR("render: compute pipeline '%s' failed: %s", desc.m_DebugName, SDL_GetError());
        return {};
    }
    const ComputePipelineHandle handle =
        core::AllocateHandle(device.m_ComputePipelines, ComputePipelineResource{ .m_Native = native });
    if (core::IsInvalidHandle(handle))
    {
        SDL_ReleaseGPUComputePipeline(device.m_Native, native);
    }
    return handle;
}

void DestroyComputePipeline(Device& device, ComputePipelineHandle handle)
{
    if (const ComputePipelineResource* resource = core::FindHandlePoolItem(device.m_ComputePipelines, handle))
    {
        SDL_ReleaseGPUComputePipeline(device.m_Native, resource->m_Native);
        core::FreeHandle(device.m_ComputePipelines, handle);
    }
}

SDL_GPUComputePipeline* GetNative(const Device& device, ComputePipelineHandle handle)
{
    const ComputePipelineResource* resource = core::FindHandlePoolItem(device.m_ComputePipelines, handle);
    return resource ? resource->m_Native : nullptr;
}

void QueueBufferReadback(Device& device, BufferHandle source, u32 size, std::vector<u8>* out)
{
    device.m_BufferReadbacks.push_back({ source, size, out });
}

SDL_GPUBuffer* GetNative(const Device& device, BufferHandle handle)
{
    const BufferResource* resource = core::FindHandlePoolItem(device.m_Buffers, handle);
    return resource ? resource->m_Native : nullptr;
}

SDL_GPUTexture* GetNative(const Device& device, TextureHandle handle)
{
    const TextureResource* resource = core::FindHandlePoolItem(device.m_Textures, handle);
    return resource ? resource->m_Native : nullptr;
}

SDL_GPUGraphicsPipeline* GetNative(const Device& device, GraphicsPipelineHandle handle)
{
    const GraphicsPipelineResource* resource = core::FindHandlePoolItem(device.m_GraphicsPipelines, handle);
    return resource ? resource->m_Native : nullptr;
}

// ------------------------------------------------------------------------------------------------ frame
bool BeginFrame(Device& device)
{
    PROFILE_ZONE("render::BeginFrame");
    device.m_CommandBuffer = SDL_AcquireGPUCommandBuffer(device.m_Native);
    if (device.m_CommandBuffer == nullptr)
    {
        CORE_LOG_ERROR("render: no command buffer: %s", SDL_GetError());
        return false;
    }
    device.m_PendingCopies.clear();
    device.m_BytesUploadedThisFrame = 0;
    device.m_RingFlushesThisFrame = 0;
    MapRing(device);
    return device.m_UploadRingMemory != nullptr;
}

void FlushUploads(Device& device)
{
    PROFILE_ZONE("render::FlushUploads");
    if (device.m_PendingCopies.empty())
    {
        return;
    }
    UnmapRing(device);
    SDL_GPUCopyPass* pass = SDL_BeginGPUCopyPass(device.m_CommandBuffer);
    for (const UploadCopy& copy : device.m_PendingCopies)
    {
        if (!core::IsInvalidHandle(copy.m_DestinationTexture))
        {
            const SDL_GPUTextureTransferInfo textureSource = { .transfer_buffer = device.m_UploadRing,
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
        const SDL_GPUTransferBufferLocation source = { .transfer_buffer = device.m_UploadRing,
                                                       .offset = copy.m_SourceOffset };
        const SDL_GPUBufferRegion destination = { .buffer = GetNative(device, copy.m_DestinationBuffer),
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
    copy.m_DestinationBuffer = destination;
    copy.m_DestinationOffset = offset;
    copy.m_Size = size;
    device.m_PendingCopies.push_back(copy);
    device.m_RingOffset = start + size;
    device.m_BytesUploadedThisFrame += size;
    return device.m_UploadRingMemory + start;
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
    std::memcpy(device.m_UploadRingMemory + start, rgba, size);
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
    std::memcpy(device.m_UploadRingMemory + start, pixels, bytes);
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
    const TextureResource* readbackTexture =
        colorReadback ? core::FindHandlePoolItem(device.m_Textures, readTexture) : nullptr;
    u32 downloadBytes = 0;
    if (readbackTexture != nullptr)
    {
        downloadBytes = readbackTexture->m_Width * readbackTexture->m_Height *
                        (readbackTexture->m_Format == TextureFormat::RGBA32F ? 16u : 4u);
        const SDL_GPUTransferBufferCreateInfo info = { .usage = SDL_GPU_TRANSFERBUFFERUSAGE_DOWNLOAD,
                                                       .size = downloadBytes,
                                                       .props = 0 };
        download = SDL_CreateGPUTransferBuffer(device.m_Native, &info);
        SDL_GPUCopyPass* pass = SDL_BeginGPUCopyPass(device.m_CommandBuffer);
        SDL_GPUTextureRegion region = {};
        region.texture = readbackTexture->m_Native;
        region.w = readbackTexture->m_Width;
        region.h = readbackTexture->m_Height;
        region.d = 1;
        const SDL_GPUTextureTransferInfo destination = { .transfer_buffer = download,
                                                         .offset = 0,
                                                         .pixels_per_row = readbackTexture->m_Width,
                                                         .rows_per_layer = readbackTexture->m_Height };
        SDL_DownloadFromGPUTexture(pass, &region, &destination);
        SDL_EndGPUCopyPass(pass);
    }
    // Queued buffer readbacks: one download transfer buffer each, copied in one copy pass.
    std::vector<SDL_GPUTransferBuffer*> bufferDownloads;
    if (!device.m_BufferReadbacks.empty())
    {
        SDL_GPUCopyPass* pass = SDL_BeginGPUCopyPass(device.m_CommandBuffer);
        for (const BufferReadback& readback : device.m_BufferReadbacks)
        {
            const SDL_GPUTransferBufferCreateInfo info = { .usage = SDL_GPU_TRANSFERBUFFERUSAGE_DOWNLOAD,
                                                           .size = readback.m_Size,
                                                           .props = 0 };
            SDL_GPUTransferBuffer* transfer = SDL_CreateGPUTransferBuffer(device.m_Native, &info);
            bufferDownloads.push_back(transfer);
            const SDL_GPUBufferRegion source = { .buffer = GetNative(device, readback.m_Source),
                                                 .offset = 0,
                                                 .size = readback.m_Size };
            const SDL_GPUTransferBufferLocation destination = { .transfer_buffer = transfer, .offset = 0 };
            SDL_DownloadFromGPUBuffer(pass, &source, &destination);
        }
        SDL_EndGPUCopyPass(pass);
    }
    SDL_GPUFence* fence = SDL_SubmitGPUCommandBufferAndAcquireFence(device.m_CommandBuffer);
    device.m_CommandBuffer = nullptr;
    bool isSubmitted = fence != nullptr;
    if (isSubmitted)
    {
        isSubmitted = SDL_WaitForGPUFences(device.m_Native, true, &fence, 1);
        SDL_ReleaseGPUFence(device.m_Native, fence);
    }
    for (size_t i = 0; i < bufferDownloads.size(); ++i)
    {
        const BufferReadback& readback = device.m_BufferReadbacks[i];
        if (isSubmitted && readback.m_Destination != nullptr)
        {
            const void* mapped = SDL_MapGPUTransferBuffer(device.m_Native, bufferDownloads[i], false);
            if (mapped != nullptr)
            {
                readback.m_Destination->assign
                (
                    static_cast<const u8*>(mapped),
                    static_cast<const u8*>(mapped) + readback.m_Size
                );
                SDL_UnmapGPUTransferBuffer(device.m_Native, bufferDownloads[i]);
            }
        }
        SDL_ReleaseGPUTransferBuffer(device.m_Native, bufferDownloads[i]);
    }
    device.m_BufferReadbacks.clear();
    if (download != nullptr)
    {
        if (isSubmitted)
        {
            const void* mapped = SDL_MapGPUTransferBuffer(device.m_Native, download, false);
            if (mapped != nullptr)
            {
                colorReadback->assign(static_cast<const u8*>(mapped), static_cast<const u8*>(mapped) + downloadBytes);
                SDL_UnmapGPUTransferBuffer(device.m_Native, download);
            }
            else
            {
                isSubmitted = false;
            }
        }
        SDL_ReleaseGPUTransferBuffer(device.m_Native, download);
    }
    if (!isSubmitted)
    {
        CORE_LOG_ERROR("render: frame submit failed: %s", SDL_GetError());
    }
    return isSubmitted;
}
}  // namespace render
