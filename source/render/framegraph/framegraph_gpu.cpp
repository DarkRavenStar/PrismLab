// source/render/framegraph/framegraph_gpu.cpp
// Frame graph execution on SDL GPU.
#include "framegraph_gpu.h"

#include <SDL3/SDL.h>
#include <SDL3/SDL_gpu.h>
#include <core/Log.h>
#include <profile/Profile.h>

namespace render
{
namespace
{
TextureFormat ToDeviceFormat(FgFormat format)
{
    switch (format)
    {
        case FgFormat::RGBA8:
            return TextureFormat::RGBA8;
        case FgFormat::RGBA16F:
            return TextureFormat::RGBA16F;
        case FgFormat::RGBA32F:
            return TextureFormat::RGBA32F;
        case FgFormat::D32F:
            return TextureFormat::D32F;
    }
    return TextureFormat::RGBA8;
}

SDL_GPULoadOp ToSdl(FgLoadOp op)
{
    switch (op)
    {
        case FgLoadOp::LOAD:
            return SDL_GPU_LOADOP_LOAD;
        case FgLoadOp::CLEAR:
            return SDL_GPU_LOADOP_CLEAR;
        case FgLoadOp::DONT_CARE:
            return SDL_GPU_LOADOP_DONT_CARE;
    }
    return SDL_GPU_LOADOP_DONT_CARE;
}

SDL_GPUStoreOp ToSdl(FgStoreOp op)
{
    return op == FgStoreOp::STORE ? SDL_GPU_STOREOP_STORE : SDL_GPU_STOREOP_DONT_CARE;
}

TextureHandle Resolve(const FrameGraph& graph, const FgGpuPool& gpuPool, FgTexture texture)
{
    const FgTextureRecord& record = graph.m_Textures[texture.m_Index];
    if (record.m_Imported)
    {
        return FgUnpackTexture(record.m_UserData);
    }
    return record.m_Slot >= 0 ? gpuPool.m_Textures[static_cast<size_t>(record.m_Slot)] : TextureHandle{};
}
}  // namespace

u64 FgPackTexture(TextureHandle handle)
{
    return (static_cast<u64>(handle.m_Generation) << 32) | handle.m_Index;
}

TextureHandle FgUnpackTexture(u64 userData)
{
    return { .m_Index = static_cast<u32>(userData & 0xffffffffu), .m_Generation = static_cast<u32>(userData >> 32) };
}

FgExecuteResult FgExecute(const FrameGraph& graph, FgPool& pool, FgGpuPool& gpuPool, Device& device)
{
    PROFILE_ZONE("render::FgExecute");
    FgExecuteResult result;
    if (!graph.m_Compiled || graph.m_Stats.m_Errors != 0)
    {
        CORE_LOG_ERROR("render: frame graph not executed (not compiled, or it has errors)");
        return result;
    }
    // Pool slots to GPU textures: create what is missing, recreate what changed description.
    gpuPool.m_Textures.resize(pool.m_Slots.size());
    gpuPool.m_Descs.resize(pool.m_Slots.size());
    gpuPool.m_Names.resize(pool.m_Slots.size());
    for (size_t s = 0; s < pool.m_Slots.size(); ++s)
    {
        const FgSlot& slot = pool.m_Slots[s];
        if (!slot.m_Alive || slot.m_UsedThisFrame == 0)
        {
            continue;
        }
        const FgTextureDesc& want = slot.m_Desc;
        const FgTextureDesc& have = gpuPool.m_Descs[s];
        const bool matches = !core::IsInvalidHandle(gpuPool.m_Textures[s]) && have.m_Width == want.m_Width &&
                             have.m_Height == want.m_Height && have.m_Format == want.m_Format;
        if (!matches)
        {
            DestroyTexture(device, gpuPool.m_Textures[s]);
            gpuPool.m_Names[s] = std::string("FgPool") + std::to_string(s);
            gpuPool.m_Textures[s] = CreateTexture
            (
                device,
                { .m_DebugName = gpuPool.m_Names[s].c_str(),
                  .m_Width = want.m_Width,
                  .m_Height = want.m_Height,
                  .m_Format = ToDeviceFormat(want.m_Format) }
            );
            gpuPool.m_Descs[s] = want;
            if (core::IsInvalidHandle(gpuPool.m_Textures[s]))
            {
                return result;
            }
        }
    }
    for (const FgGroup& group : graph.m_Groups)
    {
        if (group.m_Kind == FgPassKind::COPY)
        {
            result.m_ReadbackTexture = Resolve(graph, gpuPool, group.m_ReadbackSource);
            continue;
        }
        SDL_GPUColorTargetInfo colors[FG_MAX_COLOR_ATTACHMENTS] = {};
        const u32 colorCount = static_cast<u32>(group.m_Colors.size());
        for (u32 c = 0; c < colorCount && c < FG_MAX_COLOR_ATTACHMENTS; ++c)
        {
            const FgAttachmentPlan& a = group.m_Colors[c];
            colors[c].texture = GetNative(device, Resolve(graph, gpuPool, a.m_Texture));
            colors[c].clear_color = { a.m_Clear.m_Value[0],
                                      a.m_Clear.m_Value[1],
                                      a.m_Clear.m_Value[2],
                                      a.m_Clear.m_Value[3] };
            colors[c].load_op = ToSdl(a.m_Load);
            colors[c].store_op = ToSdl(a.m_Store);
        }
        SDL_GPUDepthStencilTargetInfo depth = {};
        if (group.m_HasDepth)
        {
            depth.texture = GetNative(device, Resolve(graph, gpuPool, group.m_Depth.m_Texture));
            depth.clear_depth = group.m_Depth.m_Clear.m_Value[0];
            depth.load_op = ToSdl(group.m_Depth.m_Load);
            depth.store_op = ToSdl(group.m_Depth.m_Store);
        }
        SDL_GPURenderPass* pass =
            SDL_BeginGPURenderPass(device.m_Command, colors, colorCount, group.m_HasDepth ? &depth : nullptr);
        if (pass == nullptr)
        {
            CORE_LOG_ERROR("render: frame graph render pass failed: %s", SDL_GetError());
            return result;
        }
        for (const u32 passIndex : group.m_Passes)
        {
            const FgPassContext context = { .m_Graph = &graph, .m_Pass = passIndex, .m_Native = pass };
            graph.m_Passes[passIndex].m_Execute(context);
        }
        SDL_EndGPURenderPass(pass);
    }
    result.m_Ok = true;
    return result;
}

void FgTrimGpuPool(FgPool& pool, FgGpuPool& gpuPool, Device& device)
{
    for (const u32 slot : FgTrimPool(pool))
    {
        if (slot < gpuPool.m_Textures.size())
        {
            DestroyTexture(device, gpuPool.m_Textures[slot]);
            gpuPool.m_Textures[slot] = {};
            gpuPool.m_Descs[slot] = {};
        }
    }
}

void FgDestroyGpuPool(FgGpuPool& gpuPool, Device& device)
{
    for (TextureHandle& texture : gpuPool.m_Textures)
    {
        DestroyTexture(device, texture);
    }
    gpuPool = FgGpuPool{};
}
}  // namespace render
