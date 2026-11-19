// source/render/framegraph/FrameGraphExecutor.cpp
// Frame graph execution on the Device command API (native Vulkan or SDL GPU).
#include "FrameGraphExecutor.h"

#include <algorithm>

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

LoadOp ToDevice(FrameGraphLoadOp op)
{
    switch (op)
    {
        case FrameGraphLoadOp::LOAD:
            return LoadOp::LOAD;
        case FrameGraphLoadOp::CLEAR:
            return LoadOp::CLEAR;
        case FrameGraphLoadOp::DONT_CARE:
            return LoadOp::DONT_CARE;
    }
    return LoadOp::DONT_CARE;
}

StoreOp ToDevice(FrameGraphStoreOp op)
{
    return op == FrameGraphStoreOp::STORE ? StoreOp::STORE : StoreOp::DONT_CARE;
}

// Pool slots whose contents must exist in memory this frame: loaded, stored, sampled or read back. The others are transient.
std::vector<u8> FindSlotsNeedingMemory(const FrameGraph& graph, size_t slotCount)
{
    std::vector<u8> needsMemory(slotCount, 0);
    const auto mark = [&](FrameGraphTexture texture)
    {
        if (!IsValid(texture) || texture.m_Index >= graph.m_Textures.size())
        {
            return;
        }
        const i32 slot = graph.m_Textures[texture.m_Index].m_PoolSlot;
        if (slot >= 0 && static_cast<size_t>(slot) < slotCount)
        {
            needsMemory[static_cast<size_t>(slot)] = 1;
        }
    };
    for (const FrameGraphCompiledPass& group : graph.m_CompiledPasses)
    {
        for (const u32 passIndex : group.m_DeclaredPasses)
        {
            const FrameGraphPassRecord& pass = graph.m_Passes[passIndex];
            for (const FrameGraphTexture texture : pass.m_SampledTextures)
            {
                mark(texture);
            }
            for (const FrameGraphTexture texture : pass.m_StorageReadTextures)
            {
                mark(texture);
            }
            for (const FrameGraphTexture texture : pass.m_StorageWriteTextures)
            {
                mark(texture);
            }
        }
        mark(group.m_ReadbackSource);
        for (const FrameGraphTexture texture : group.m_SampledTextures)
        {
            mark(texture);
        }
        for (const FrameGraphAttachmentPlan& attachment : group.m_ColorAttachments)
        {
            if (attachment.m_LoadOp == FrameGraphLoadOp::LOAD || attachment.m_StoreOp == FrameGraphStoreOp::STORE)
            {
                mark(attachment.m_Texture);
            }
        }
        if (group.m_HasDepth && (group.m_DepthAttachment.m_LoadOp == FrameGraphLoadOp::LOAD ||
                                 group.m_DepthAttachment.m_StoreOp == FrameGraphStoreOp::STORE))
        {
            mark(group.m_DepthAttachment.m_Texture);
        }
    }
    return needsMemory;
}

constexpr u64 NOT_IN_BLOCK = ~0ull;

// The device texture of a pool slot. Depth is sampled (the Hi-Z build reads it) and R32F is a compute storage texture (the Hi-Z
// levels) unless the slot is transient: lazily allocated memory allows attachment usage only.
TextureDesc MakeSlotTextureDesc(const char* debugName, const FrameGraphTextureDesc& want, bool isTransient)
{
    return { .m_DebugName = debugName,
             .m_Width = want.m_Width,
             .m_Height = want.m_Height,
             .m_Format = ToDeviceFormat(want.m_Format),
             .m_IsSampledDepth = want.m_Format == FrameGraphTextureFormat::D32F && !isTransient,
             .m_IsComputeWritable = want.m_Format == FrameGraphTextureFormat::R32F,
             .m_IsTransient = isTransient };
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
// Places every pool slot that needs memory this frame in one aliasing block (PlanAliasing). The textures and the block are
// rebuilt only when the placement changes (a new slot, another size); a steady frame reuses them.
bool PlaceAliasedSlots
(
    const FrameGraph& graph,
    FrameGraphPool& pool,
    FrameGraphGpuPool& gpuPool,
    Device& device,
    const std::vector<u8>& needsMemory
)
{
    const size_t slotCount = pool.m_Slots.size();
    std::vector<u64> bytes(slotCount, 0);
    std::vector<u64> alignments(slotCount, 1);
    std::vector<TextureDesc> descs(slotCount);
    u32 memoryTypeBits = ~0u;
    for (size_t slotIndex = 0; slotIndex < slotCount; ++slotIndex)
    {
        const FrameGraphPoolSlot& slot = pool.m_Slots[slotIndex];
        const bool isLazy = needsMemory[slotIndex] == 0 && HasTier(device.m_Capabilities, DEVICE_TIER_TRANSIENT);
        if (!slot.m_IsAlive || slot.m_UseCountThisFrame == 0 || isLazy)
        {
            continue;  // unused, or lazily allocated (no real memory to share)
        }
        descs[slotIndex] = MakeSlotTextureDesc("FrameGraphAliased", slot.m_Desc, false);
        const TextureMemoryRequirements requirements = GetTextureMemoryRequirements(device, descs[slotIndex]);
        bytes[slotIndex] = requirements.m_Size;
        alignments[slotIndex] = requirements.m_Alignment;
        memoryTypeBits &= requirements.m_MemoryTypeBits;
    }
    const FrameGraphAliasingPlan plan = PlanAliasing(graph, bytes, alignments);
    std::vector<u64> offsets(slotCount, NOT_IN_BLOCK);
    for (size_t slotIndex = 0; slotIndex < slotCount; ++slotIndex)
    {
        offsets[slotIndex] = plan.m_IsPlaced[slotIndex] ? plan.m_Offsets[slotIndex] : NOT_IN_BLOCK;
    }
    bool isSame = offsets == gpuPool.m_BlockOffsets && gpuPool.m_Block.m_Size >= plan.m_TotalBytes;
    for (size_t slotIndex = 0; slotIndex < slotCount && isSame; ++slotIndex)
    {
        const FrameGraphTextureDesc& have = gpuPool.m_Descs[slotIndex];
        const FrameGraphTextureDesc& want = pool.m_Slots[slotIndex].m_Desc;
        isSame = offsets[slotIndex] == NOT_IN_BLOCK ||
                 (have.m_Width == want.m_Width && have.m_Height == want.m_Height && have.m_Format == want.m_Format);
    }
    if (isSame)
    {
        return true;
    }
    // Rebuild: drop the textures placed in the old block and every texture of a slot that moves into the new one.
    for (size_t slotIndex = 0; slotIndex < slotCount; ++slotIndex)
    {
        const bool wasPlaced = slotIndex < gpuPool.m_BlockOffsets.size() && gpuPool.m_BlockOffsets[slotIndex] != NOT_IN_BLOCK;
        if (wasPlaced || offsets[slotIndex] != NOT_IN_BLOCK)
        {
            DestroyTexture(device, gpuPool.m_Textures[slotIndex]);
            gpuPool.m_Textures[slotIndex] = {};
            gpuPool.m_Descs[slotIndex] = {};
        }
    }
    DestroyAliasingBlock(device, gpuPool.m_Block);
    gpuPool.m_BlockOffsets.assign(slotCount, NOT_IN_BLOCK);
    gpuPool.m_AliasedBytes = 0;
    gpuPool.m_UnaliasedBytes = 0;
    if (plan.m_TotalBytes == 0)
    {
        return true;
    }
    u64 blockAlignment = 1;
    for (const u64 alignment : alignments)
    {
        blockAlignment = std::max(blockAlignment, alignment);
    }
    if (!CreateAliasingBlock(device, plan.m_TotalBytes, blockAlignment, memoryTypeBits, gpuPool.m_Block))
    {
        CORE_LOG_ERROR("render: aliasing block of %llu bytes failed", static_cast<unsigned long long>(plan.m_TotalBytes));
        return false;
    }
    for (size_t slotIndex = 0; slotIndex < slotCount; ++slotIndex)
    {
        if (offsets[slotIndex] == NOT_IN_BLOCK)
        {
            continue;
        }
        gpuPool.m_DebugNames[slotIndex] = std::string("FrameGraphAliased") + std::to_string(slotIndex);
        descs[slotIndex].m_DebugName = gpuPool.m_DebugNames[slotIndex].c_str();
        gpuPool.m_Textures[slotIndex] = CreateAliasedTexture(device, descs[slotIndex], gpuPool.m_Block, offsets[slotIndex]);
        if (core::IsNullHandle(gpuPool.m_Textures[slotIndex]))
        {
            return false;
        }
        gpuPool.m_Descs[slotIndex] = pool.m_Slots[slotIndex].m_Desc;
        gpuPool.m_IsTransient[slotIndex] = 0;
    }
    gpuPool.m_BlockOffsets = offsets;
    gpuPool.m_AliasedBytes = plan.m_TotalBytes;
    gpuPool.m_UnaliasedBytes = plan.m_UnaliasedBytes;
    return true;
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
    Device& device,
    const RenderContext& context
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
    gpuPool.m_IsTransient.resize(pool.m_Slots.size(), 0);
    const std::vector<u8> needsMemory = FindSlotsNeedingMemory(graph, pool.m_Slots.size());
    if (HasTier(device.m_Capabilities, DEVICE_TIER_ALIASING) && device.m_Backend == DeviceBackend::VULKAN)
    {
        if (!PlaceAliasedSlots(graph, pool, gpuPool, device, needsMemory))
        {
            return result;
        }
    }
    for (size_t slotIndex = 0; slotIndex < pool.m_Slots.size(); ++slotIndex)
    {
        const FrameGraphPoolSlot& slot = pool.m_Slots[slotIndex];
        if (!slot.m_IsAlive || slot.m_UseCountThisFrame == 0)
        {
            continue;
        }
        if (slotIndex < gpuPool.m_BlockOffsets.size() && gpuPool.m_BlockOffsets[slotIndex] != NOT_IN_BLOCK)
        {
            continue;  // placed in the aliasing block
        }
        const FrameGraphTextureDesc& want = slot.m_Desc;
        const FrameGraphTextureDesc& have = gpuPool.m_Descs[slotIndex];
        const u8 isTransient = needsMemory[slotIndex] == 0 ? 1 : 0;
        const bool matches = !core::IsNullHandle(gpuPool.m_Textures[slotIndex]) && have.m_Width == want.m_Width &&
                             have.m_Height == want.m_Height && have.m_Format == want.m_Format &&
                             gpuPool.m_IsTransient[slotIndex] == isTransient;
        if (!matches)
        {
            DestroyTexture(device, gpuPool.m_Textures[slotIndex]);
            gpuPool.m_DebugNames[slotIndex] = std::string("FrameGraphPool") + std::to_string(slotIndex);
            gpuPool.m_Textures[slotIndex] = CreateTexture
            (
                device,
                MakeSlotTextureDesc(gpuPool.m_DebugNames[slotIndex].c_str(), want, isTransient != 0)
            );
            gpuPool.m_Descs[slotIndex] = want;
            gpuPool.m_IsTransient[slotIndex] = isTransient;
            if (core::IsNullHandle(gpuPool.m_Textures[slotIndex]))
            {
                return result;
            }
        }
    }
    // After the pool, so a frame that cannot get its textures does no CPU work; before the first command, so recording reads
    // finished data.
    result.m_PreparedPassCount = RunFrameGraphPrepares(graph, context);
    for (const FrameGraphCompiledPass& group : graph.m_CompiledPasses)
    {
        if (group.m_Type == FrameGraphPassType::COPY)
        {
            // The copy itself is recorded by EndFrame; every readback is kept (not only the last) and its callback runs here.
            result.m_ReadbackTexture = FindGpuTexture(graph, gpuPool, group.m_ReadbackSource);
            result.m_ReadbackTextures.push_back(result.m_ReadbackTexture);
        }
        if (group.m_Type == FrameGraphPassType::COPY || group.m_Type == FrameGraphPassType::COMPUTE ||
            group.m_Type == FrameGraphPassType::TRANSFER)
        {
            // No render pass: the callback records its own compute passes (BeginComputePass) or copies, in declaration order.
            for (const u32 passIndex : group.m_DeclaredPasses)
            {
                const FrameGraphPassContext passContext = { .m_Graph = &graph, .m_PassIndex = passIndex, .m_GpuPool = &gpuPool };
                graph.m_Passes[passIndex].m_Execute(passContext);
            }
            continue;
        }
        RenderPassDesc passDesc;
        passDesc.m_DebugName =
            group.m_DeclaredPasses.empty() ? "" : graph.m_Passes[group.m_DeclaredPasses.front()].m_Name.c_str();
        passDesc.m_ColorCount =
            std::min(static_cast<u32>(group.m_ColorAttachments.size()), std::min(FRAME_GRAPH_MAX_COLOR_ATTACHMENTS, MAX_COLOR_ATTACHMENTS));
        for (u32 c = 0; c < passDesc.m_ColorCount; ++c)
        {
            const FrameGraphAttachmentPlan& a = group.m_ColorAttachments[c];
            ColorAttachment& color = passDesc.m_Colors[c];
            color.m_Texture = FindGpuTexture(graph, gpuPool, a.m_Texture);
            for (u32 channel = 0; channel < 4; ++channel)
            {
                color.m_ClearColor[channel] = a.m_ClearValue.m_Value[channel];
            }
            color.m_LoadOp = ToDevice(a.m_LoadOp);
            color.m_StoreOp = ToDevice(a.m_StoreOp);
        }
        passDesc.m_HasDepth = group.m_HasDepth;
        if (group.m_HasDepth)
        {
            passDesc.m_Depth.m_Texture = FindGpuTexture(graph, gpuPool, group.m_DepthAttachment.m_Texture);
            passDesc.m_Depth.m_ClearDepth = group.m_DepthAttachment.m_ClearValue.m_Value[0];
            passDesc.m_Depth.m_LoadOp = ToDevice(group.m_DepthAttachment.m_LoadOp);
            passDesc.m_Depth.m_StoreOp = ToDevice(group.m_DepthAttachment.m_StoreOp);
        }
        if (!BeginRenderPass(device, passDesc))
        {
            CORE_LOG_ERROR("render: frame graph render pass failed");
            return result;
        }
        for (const u32 passIndex : group.m_DeclaredPasses)
        {
            const FrameGraphPassContext passContext = { .m_Graph = &graph, .m_PassIndex = passIndex, .m_GpuPool = &gpuPool };
            graph.m_Passes[passIndex].m_Execute(passContext);
        }
        EndRenderPass(device);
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
    DestroyAliasingBlock(device, gpuPool.m_Block);
    gpuPool = FrameGraphGpuPool{};
}
}  // namespace render
