// source/render/framegraph/FrameGraphExecutor.cpp
// Frame graph execution on SDL GPU.
#include "FrameGraphExecutor.h"

#include <SDL3/SDL.h>
#include <SDL3/SDL_gpu.h>
#include <core/Log.h>
#include <profile/Profile.h>

namespace render
{
namespace
{
TextureFormat ToDeviceFormat(FrameGraphTextureFormat format)
{
    switch (format)
    {
        case FrameGraphTextureFormat::RGBA8:
            return TextureFormat::RGBA8;
        case FrameGraphTextureFormat::RGBA16F:
            return TextureFormat::RGBA16F;
        case FrameGraphTextureFormat::RGBA32F:
            return TextureFormat::RGBA32F;
        case FrameGraphTextureFormat::D32F:
            return TextureFormat::D32F;
        case FrameGraphTextureFormat::R32F:
            return TextureFormat::R32F;
    }
    return TextureFormat::RGBA8;
}

SDL_GPULoadOp ToSdl(FrameGraphLoadOp op)
{
    switch (op)
    {
        case FrameGraphLoadOp::LOAD:
            return SDL_GPU_LOADOP_LOAD;
        case FrameGraphLoadOp::CLEAR:
            return SDL_GPU_LOADOP_CLEAR;
        case FrameGraphLoadOp::DONT_CARE:
            return SDL_GPU_LOADOP_DONT_CARE;
    }
    return SDL_GPU_LOADOP_DONT_CARE;
}

SDL_GPUStoreOp ToSdl(FrameGraphStoreOp op)
{
    return op == FrameGraphStoreOp::STORE ? SDL_GPU_STOREOP_STORE : SDL_GPU_STOREOP_DONT_CARE;
}

TextureHandle FindGpuTexture(const FrameGraph& graph, const FrameGraphGpuPool& gpuPool, FrameGraphTexture texture)
{
    const FrameGraphTextureRecord& record = graph.m_Textures[texture.m_Index];
    if (record.m_IsImported)
    {
        return UnpackTextureHandle(record.m_ExternalHandle);
    }
    return record.m_PoolSlot >= 0 ? gpuPool.m_Textures[static_cast<size_t>(record.m_PoolSlot)] : TextureHandle{};
}
}  // namespace

u64 PackTextureHandle(TextureHandle handle)
{
    return (static_cast<u64>(handle.m_Generation) << 32) | handle.m_Index;
}

TextureHandle UnpackTextureHandle(u64 userData)
{
    return { .m_Index = static_cast<u32>(userData & 0xffffffffu), .m_Generation = static_cast<u32>(userData >> 32) };
}

u64 PackBufferHandle(BufferHandle handle)
{
    return (static_cast<u64>(handle.m_Generation) << 32) | handle.m_Index;
}

BufferHandle UnpackBufferHandle(u64 userData)
{
    return { .m_Index = static_cast<u32>(userData & 0xffffffffu), .m_Generation = static_cast<u32>(userData >> 32) };
}

TextureHandle ResolveGraphTexture(const FrameGraphPassContext& context, FrameGraphTexture texture)
{
    if (context.m_Graph == nullptr || context.m_GpuPool == nullptr ||
        texture.m_Index >= context.m_Graph->m_Textures.size())
    {
        return {};
    }
    return FindGpuTexture(*context.m_Graph, *context.m_GpuPool, texture);
}

BufferHandle ResolveGraphBuffer(const FrameGraphPassContext& context, FrameGraphBuffer buffer)
{
    if (context.m_Graph == nullptr || buffer.m_Index >= context.m_Graph->m_Buffers.size())
    {
        return {};
    }
    return UnpackBufferHandle(context.m_Graph->m_Buffers[buffer.m_Index].m_ExternalHandle);
}

FrameGraphExecuteResult ExecuteFrameGraph(
    const FrameGraph& graph,
    FrameGraphPool& pool,
    FrameGraphGpuPool& gpuPool,
    Device& device
)
{
    PROFILE_ZONE("render::ExecuteFrameGraph");
    FrameGraphExecuteResult result;
    if (!graph.m_IsCompiled || graph.m_Stats.m_ErrorCount != 0)
    {
        CORE_LOG_ERROR("render: frame graph not executed (not compiled, or it has errors)");
        return result;
    }
    // Pool slots to GPU textures: create what is missing, recreate what changed description.
    gpuPool.m_Textures.resize(pool.m_Slots.size());
    gpuPool.m_Descs.resize(pool.m_Slots.size());
    gpuPool.m_DebugNames.resize(pool.m_Slots.size());
    for (size_t slotIndex = 0; slotIndex < pool.m_Slots.size(); ++slotIndex)
    {
        const FrameGraphPoolSlot& slot = pool.m_Slots[slotIndex];
        if (!slot.m_IsAlive || slot.m_UseCountThisFrame == 0)
        {
            continue;
        }
        const FrameGraphTextureDesc& want = slot.m_Desc;
        const FrameGraphTextureDesc& have = gpuPool.m_Descs[slotIndex];
        const bool matches = !core::IsInvalidHandle(gpuPool.m_Textures[slotIndex]) && have.m_Width == want.m_Width &&
                             have.m_Height == want.m_Height && have.m_Format == want.m_Format;
        if (!matches)
        {
            DestroyTexture(device, gpuPool.m_Textures[slotIndex]);
            gpuPool.m_DebugNames[slotIndex] = std::string("FrameGraphPool") + std::to_string(slotIndex);
            gpuPool.m_Textures[slotIndex] = CreateTexture
            (
                device,
                { .m_DebugName = gpuPool.m_DebugNames[slotIndex].c_str(),
                  .m_Width = want.m_Width,
                  .m_Height = want.m_Height,
                  .m_Format = ToDeviceFormat(want.m_Format),
                  .m_IsSampledDepth = want.m_Format == FrameGraphTextureFormat::D32F,  // Hi-Z reads the depth
                  .m_IsComputeWritable = want.m_Format == FrameGraphTextureFormat::R32F }
            );
            gpuPool.m_Descs[slotIndex] = want;
            if (core::IsInvalidHandle(gpuPool.m_Textures[slotIndex]))
            {
                return result;
            }
        }
    }
    for (const FrameGraphCompiledPass& group : graph.m_CompiledPasses)
    {
        if (group.m_Kind == FrameGraphPassKind::COPY)
        {
            result.m_ReadbackTexture = FindGpuTexture(graph, gpuPool, group.m_ReadbackSource);
            continue;
        }
        if (group.m_Kind == FrameGraphPassKind::COMPUTE || group.m_Kind == FrameGraphPassKind::TRANSFER)
        {
            // No render pass: the callback records its own compute passes or copies in declaration order.
            for (const u32 passIndex : group.m_DeclaredPasses)
            {
                const FrameGraphPassContext context = { .m_Graph = &graph,
                                                        .m_PassIndex = passIndex,
                                                        .m_NativeRenderPass = nullptr,
                                                        .m_GpuPool = &gpuPool };
                graph.m_Passes[passIndex].m_Execute(context);
            }
            continue;
        }
        SDL_GPUColorTargetInfo colorTargets[FRAME_GRAPH_MAX_COLOR_ATTACHMENTS] = {};
        const u32 colorCount = static_cast<u32>(group.m_ColorAttachments.size());
        for (u32 c = 0; c < colorCount && c < FRAME_GRAPH_MAX_COLOR_ATTACHMENTS; ++c)
        {
            const FrameGraphAttachmentPlan& a = group.m_ColorAttachments[c];
            colorTargets[c].texture = GetNative(device, FindGpuTexture(graph, gpuPool, a.m_Texture));
            colorTargets[c].clear_color = { a.m_ClearValue.m_Value[0],
                                            a.m_ClearValue.m_Value[1],
                                            a.m_ClearValue.m_Value[2],
                                            a.m_ClearValue.m_Value[3] };
            colorTargets[c].load_op = ToSdl(a.m_LoadOp);
            colorTargets[c].store_op = ToSdl(a.m_StoreOp);
        }
        SDL_GPUDepthStencilTargetInfo depthTarget = {};
        if (group.m_HasDepth)
        {
            depthTarget.texture = GetNative(device, FindGpuTexture(graph, gpuPool, group.m_DepthAttachment.m_Texture));
            depthTarget.clear_depth = group.m_DepthAttachment.m_ClearValue.m_Value[0];
            depthTarget.load_op = ToSdl(group.m_DepthAttachment.m_LoadOp);
            depthTarget.store_op = ToSdl(group.m_DepthAttachment.m_StoreOp);
        }
        SDL_GPURenderPass* renderPass = SDL_BeginGPURenderPass
        (
            device.m_CommandBuffer,
            colorTargets,
            colorCount,
            group.m_HasDepth ? &depthTarget : nullptr
        );
        if (renderPass == nullptr)
        {
            CORE_LOG_ERROR("render: frame graph render pass failed: %s", SDL_GetError());
            return result;
        }
        for (const u32 passIndex : group.m_DeclaredPasses)
        {
            const FrameGraphPassContext context = { .m_Graph = &graph,
                                                    .m_PassIndex = passIndex,
                                                    .m_NativeRenderPass = renderPass,
                                                    .m_GpuPool = &gpuPool };
            graph.m_Passes[passIndex].m_Execute(context);
        }
        SDL_EndGPURenderPass(renderPass);
    }
    result.m_Ok = true;
    return result;
}

void TrimGpuPool(FrameGraphPool& pool, FrameGraphGpuPool& gpuPool, Device& device)
{
    for (const u32 slot : TrimPool(pool))
    {
        if (slot < gpuPool.m_Textures.size())
        {
            DestroyTexture(device, gpuPool.m_Textures[slot]);
            gpuPool.m_Textures[slot] = {};
            gpuPool.m_Descs[slot] = {};
        }
    }
}

void DestroyGpuPool(FrameGraphGpuPool& gpuPool, Device& device)
{
    for (TextureHandle& texture : gpuPool.m_Textures)
    {
        DestroyTexture(device, texture);
    }
    gpuPool = FrameGraphGpuPool{};
}
}  // namespace render
