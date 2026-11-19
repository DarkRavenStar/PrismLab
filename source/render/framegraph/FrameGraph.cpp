// source/render/framegraph/FrameGraph.cpp
// Frame graph: declaration, compile (cull, validate, merge, ops, lifetimes, pool slots) and the debug view.
#include "FrameGraph.h"

#include <algorithm>
#include <cstdio>
#include <span>

#include <core/Array.h>

#include <jobs/JobSystem.h>
#include <profile/Profile.h>

#include "../RenderSystems.h"

namespace render
{
u32 BytesPerPixel(FrameGraphTextureFormat format)
{
    switch (format)
    {
        case FrameGraphTextureFormat::RGBA8:
            return 4;
        case FrameGraphTextureFormat::RGBA16F:
            return 8;
        case FrameGraphTextureFormat::RGBA32F:
            return 16;
        case FrameGraphTextureFormat::D32F:
            return 4;
        case FrameGraphTextureFormat::R32F:
            return 4;
    }
    return 4;
}

bool IsDepthFormat(FrameGraphTextureFormat format)
{
    return format == FrameGraphTextureFormat::D32F;
}

const char* TextureFormatName(FrameGraphTextureFormat format)
{
    switch (format)
    {
        case FrameGraphTextureFormat::RGBA8:
            return "RGBA8";
        case FrameGraphTextureFormat::RGBA16F:
            return "RGBA16F";
        case FrameGraphTextureFormat::RGBA32F:
            return "RGBA32F";
        case FrameGraphTextureFormat::D32F:
            return "D32F";
        case FrameGraphTextureFormat::R32F:
            return "R32F";
    }
    return "?";
}

FrameGraphAliasingPlan PlanAliasing
(
    const FrameGraph& graph,
    const std::vector<u64>& slotBytes,
    const std::vector<u64>& slotAlignments
)
{
    const size_t slotCount = slotBytes.size();
    FrameGraphAliasingPlan plan;
    plan.m_Offsets.assign(slotCount, 0);
    plan.m_IsPlaced.assign(slotCount, 0);
    // Lifetime of a slot: the union of the compiled-pass ranges of the textures assigned to it this frame.
    std::vector<i32> first(slotCount, -1);
    std::vector<i32> last(slotCount, -1);
    for (const FrameGraphTextureRecord& record : graph.m_Textures)
    {
        if (record.m_PoolSlot < 0 || static_cast<size_t>(record.m_PoolSlot) >= slotCount || record.m_FirstCompiledPass < 0)
        {
            continue;
        }
        const size_t slot = static_cast<size_t>(record.m_PoolSlot);
        first[slot] = first[slot] < 0 ? record.m_FirstCompiledPass : std::min(first[slot], record.m_FirstCompiledPass);
        last[slot] = std::max(last[slot], record.m_LastCompiledPass);
    }
    std::vector<u32> order;
    for (u32 slot = 0; slot < slotCount; ++slot)
    {
        if (first[slot] >= 0 && slotBytes[slot] > 0)
        {
            order.push_back(slot);
        }
    }
    std::sort
    (
        order.begin(),
        order.end(),
        [&](u32 a, u32 b)
        {
            return slotBytes[a] != slotBytes[b] ? slotBytes[a] > slotBytes[b] : a < b;
        }
    );
    std::vector<u32> placed;
    for (const u32 slot : order)
    {
        const u64 alignment = std::max<u64>(1, slot < slotAlignments.size() ? slotAlignments[slot] : 1);
        // Candidate offsets: 0 and the end of every placed slot that is alive at the same time.
        std::vector<u64> candidates = { 0 };
        for (const u32 other : placed)
        {
            const bool overlapsInTime = first[slot] <= last[other] && first[other] <= last[slot];
            if (overlapsInTime)
            {
                candidates.push_back(plan.m_Offsets[other] + slotBytes[other]);
            }
        }
        std::sort(candidates.begin(), candidates.end());
        for (u64 candidate : candidates)
        {
            const u64 offset = (candidate + alignment - 1) / alignment * alignment;
            bool fits = true;
            for (const u32 other : placed)
            {
                const bool overlapsInTime = first[slot] <= last[other] && first[other] <= last[slot];
                const bool overlapsInMemory =
                    offset < plan.m_Offsets[other] + slotBytes[other] && plan.m_Offsets[other] < offset + slotBytes[slot];
                fits = fits && !(overlapsInTime && overlapsInMemory);
            }
            if (fits)
            {
                plan.m_Offsets[slot] = offset;
                break;
            }
        }
        plan.m_IsPlaced[slot] = 1;
        plan.m_TotalBytes = std::max(plan.m_TotalBytes, plan.m_Offsets[slot] + slotBytes[slot]);
        plan.m_UnaliasedBytes += slotBytes[slot];
        placed.push_back(slot);
    }
    return plan;
}

const char* LoadOpName(FrameGraphLoadOp op)
{
    switch (op)
    {
        case FrameGraphLoadOp::LOAD:
            return "LOAD";
        case FrameGraphLoadOp::CLEAR:
            return "CLEAR";
        case FrameGraphLoadOp::DONT_CARE:
            return "DONT_CARE";
    }
    return "?";
}

const char* StoreOpName(FrameGraphStoreOp op)
{
    return op == FrameGraphStoreOp::STORE ? "STORE" : "DONT_CARE";
}

const char* PassTypeName(FrameGraphPassType kind)
{
    switch (kind)
    {
        case FrameGraphPassType::RENDER:
            return "render pass";
        case FrameGraphPassType::COPY:
            return "copy";
        case FrameGraphPassType::COMPUTE:
            return "compute";
        case FrameGraphPassType::TRANSFER:
            return "transfer";
    }
    return "?";
}

const char* HazardName(FrameGraphHazard hazard)
{
    switch (hazard)
    {
        case FrameGraphHazard::READ_AFTER_WRITE:
            return "RAW";
        case FrameGraphHazard::WRITE_AFTER_READ:
            return "WAR";
        case FrameGraphHazard::WRITE_AFTER_WRITE:
            return "WAW";
    }
    return "?";
}

// ------------------------------------------------------------------------------------------------ declaring
void ResetFrameGraph(FrameGraph& graph)
{
    graph = FrameGraph{};
}

namespace
{
FrameGraphTexture AddTexture(
    FrameGraph& graph,
    const FrameGraphTextureDesc& desc,
    bool isImported,
    bool hasContent,
    u64 userData
)
{
    FrameGraphTextureRecord record;
    record.m_NameStorage = desc.m_DebugName ? desc.m_DebugName : "";
    record.m_Desc = desc;
    record.m_Desc.m_DebugName = record.m_NameStorage.c_str();
    record.m_IsImported = isImported;
    record.m_HasContent = hasContent;
    record.m_ExternalHandle = userData;
    graph.m_Textures.push_back(std::move(record));
    // The std::string moved with the record: point the name at its final home (vector growth moves all of them).
    for (FrameGraphTextureRecord& r : graph.m_Textures)
    {
        r.m_Desc.m_DebugName = r.m_NameStorage.c_str();
    }
    return { static_cast<u32>(graph.m_Textures.size() - 1) };
}

bool SameTexture(FrameGraphTexture a, FrameGraphTexture b)
{
    return a.m_Index == b.m_Index;
}
}  // namespace

FrameGraphTexture ImportTexture(FrameGraph& graph, const FrameGraphTextureDesc& desc, bool hasContent, u64 userData)
{
    return AddTexture(graph, desc, true, hasContent, userData);
}

FrameGraphBuffer ImportBuffer(FrameGraph& graph, const FrameGraphBufferDesc& desc, bool hasContent, u64 externalHandle)
{
    FrameGraphBufferRecord record;
    record.m_NameStorage = desc.m_DebugName ? desc.m_DebugName : "";
    record.m_Desc = desc;
    record.m_HasContent = hasContent;
    record.m_ExternalHandle = externalHandle;
    graph.m_Buffers.push_back(std::move(record));
    for (FrameGraphBufferRecord& r : graph.m_Buffers)
    {
        r.m_Desc.m_DebugName = r.m_NameStorage.c_str();
    }
    return { static_cast<u32>(graph.m_Buffers.size() - 1) };
}

void MarkOutput(FrameGraph& graph, FrameGraphTexture texture)
{
    graph.m_Outputs.push_back(texture);
}

void AddPass(
    FrameGraph& graph,
    const char* name,
    const std::function<void(FrameGraphPassBuilder&)>& setup,
    FrameGraphExecuteCallback execute
)
{
    AddPass(graph, name, setup, FrameGraphPrepareCallback{}, std::move(execute));
}

void AddPass(
    FrameGraph& graph,
    const char* name,
    const std::function<void(FrameGraphPassBuilder&)>& setup,
    FrameGraphPrepareCallback prepare,
    FrameGraphExecuteCallback execute
)
{
    FrameGraphPassRecord pass;
    pass.m_Name = name;
    pass.m_Prepare = std::move(prepare);
    pass.m_Execute = std::move(execute);
    graph.m_Passes.push_back(std::move(pass));
    FrameGraphPassBuilder builder = { .m_Graph = &graph, .m_PassIndex = static_cast<u32>(graph.m_Passes.size() - 1) };
    setup(builder);
}

u32 RunFrameGraphPrepares(const FrameGraph& graph, const RenderContext& context)
{
    PROFILE_ZONE("render::RunFrameGraphPrepares");
    if (!graph.m_IsCompiled || graph.m_Stats.m_ErrorCount != 0)
    {
        return 0;
    }
    u32 preparedCount = 0;
    jobs::Counter counter;
    // The compiled passes hold exactly the passes that survived culling, so a culled pass is never looked at.
    for (const FrameGraphCompiledPass& group : graph.m_CompiledPasses)
    {
        for (const u32 passIndex : group.m_DeclaredPasses)
        {
            const FrameGraphPassRecord* pass = &graph.m_Passes[passIndex];
            if (!pass->m_Prepare)
            {
                continue;
            }
            ++preparedCount;
            if (context.m_Jobs == nullptr)
            {
                pass->m_Prepare();
                continue;
            }
            // The job name is a literal: the profiler keeps the pointer, and pass names die with the frame's graph.
            context.m_Jobs->Submit
            (
                "render::FrameGraphPrepare",
                &counter,
                [pass]()
                {
                    pass->m_Prepare();
                }
            );
        }
    }
    if (context.m_Jobs != nullptr)
    {
        context.m_Jobs->Wait(counter);
    }
    return preparedCount;
}

FrameGraphTexture CreateTransientTexture(FrameGraphPassBuilder& builder, const FrameGraphTextureDesc& desc)
{
    const FrameGraphTexture texture = AddTexture(*builder.m_Graph, desc, false, false, 0);
    builder.m_Graph->m_Passes[builder.m_PassIndex].m_CreatedTextures.push_back(texture);
    return texture;
}

void WriteColorAttachment(
    FrameGraphPassBuilder& builder,
    FrameGraphTexture texture,
    const FrameGraphAttachmentDesc& desc
)
{
    builder.m_Graph->m_Passes[builder.m_PassIndex].m_ColorAttachments.push_back({ texture, desc });
}

void WriteDepthAttachment(
    FrameGraphPassBuilder& builder,
    FrameGraphTexture texture,
    const FrameGraphAttachmentDesc& desc
)
{
    builder.m_Graph->m_Passes[builder.m_PassIndex].m_DepthAttachment = { texture, desc };
}

void SampleTexture(FrameGraphPassBuilder& builder, FrameGraphTexture texture)
{
    builder.m_Graph->m_Passes[builder.m_PassIndex].m_SampledTextures.push_back(texture);
}

void ReadbackTexture(FrameGraphPassBuilder& builder, FrameGraphTexture texture)
{
    FrameGraphPassRecord& pass = builder.m_Graph->m_Passes[builder.m_PassIndex];
    pass.m_Type = FrameGraphPassType::COPY;
    pass.m_ReadbackSource = texture;
    pass.m_HasSideEffect = true;  // the CPU wants the pixels: the pass and its producers are never culled
}

void MarkSideEffect(FrameGraphPassBuilder& builder)
{
    builder.m_Graph->m_Passes[builder.m_PassIndex].m_HasSideEffect = true;
}

void SetPassType(FrameGraphPassBuilder& builder, FrameGraphPassType kind)
{
    builder.m_Graph->m_Passes[builder.m_PassIndex].m_Type = kind;
}

void ReadBuffer(FrameGraphPassBuilder& builder, FrameGraphBuffer buffer)
{
    builder.m_Graph->m_Passes[builder.m_PassIndex].m_ReadBuffers.push_back(buffer);
}

void WriteBuffer(FrameGraphPassBuilder& builder, FrameGraphBuffer buffer)
{
    builder.m_Graph->m_Passes[builder.m_PassIndex].m_WriteBuffers.push_back(buffer);
}

void ReadStorageTexture(FrameGraphPassBuilder& builder, FrameGraphTexture texture)
{
    builder.m_Graph->m_Passes[builder.m_PassIndex].m_StorageReadTextures.push_back(texture);
}

void WriteStorageTexture(FrameGraphPassBuilder& builder, FrameGraphTexture texture)
{
    builder.m_Graph->m_Passes[builder.m_PassIndex].m_StorageWriteTextures.push_back(texture);
}

// ------------------------------------------------------------------------------------------------ compiling
namespace
{
// Textures a pass reads (their contents matter to it).
// The lists are reserved by CompileFrameGraph for the largest pass, so these pushes never allocate.
void CollectReadTextures(const FrameGraphPassRecord& pass, core::Array<FrameGraphTexture>& out)
{
    core::Clear(out);
    for (const FrameGraphTexture t : pass.m_SampledTextures)
    {
        core::Push(out, t);
    }
    for (const FrameGraphTexture t : pass.m_StorageReadTextures)
    {
        core::Push(out, t);
    }
    for (const FrameGraphAttachment& c : pass.m_ColorAttachments)
    {
        if (c.m_Desc.m_KeepsContents)
        {
            core::Push(out, c.m_Texture);
        }
    }
    if (IsValid(pass.m_DepthAttachment.m_Texture) && pass.m_DepthAttachment.m_Desc.m_KeepsContents)
    {
        core::Push(out, pass.m_DepthAttachment.m_Texture);
    }
    if (IsValid(pass.m_ReadbackSource))
    {
        core::Push(out, pass.m_ReadbackSource);
    }
}

// Textures a pass writes.
void CollectWrittenTextures(const FrameGraphPassRecord& pass, core::Array<FrameGraphTexture>& out)
{
    core::Clear(out);
    for (const FrameGraphAttachment& c : pass.m_ColorAttachments)
    {
        core::Push(out, c.m_Texture);
    }
    if (IsValid(pass.m_DepthAttachment.m_Texture))
    {
        core::Push(out, pass.m_DepthAttachment.m_Texture);
    }
    for (const FrameGraphTexture t : pass.m_StorageWriteTextures)
    {
        core::Push(out, t);
    }
}

bool ContainsBuffer(const std::vector<FrameGraphBuffer>& list, FrameGraphBuffer buffer)
{
    for (const FrameGraphBuffer b : list)
    {
        if (b.m_Index == buffer.m_Index)
        {
            return true;
        }
    }
    return false;
}

bool Contains(std::span<const FrameGraphTexture> list, FrameGraphTexture texture)
{
    for (const FrameGraphTexture t : list)
    {
        if (SameTexture(t, texture))
        {
            return true;
        }
    }
    return false;
}

void AddDiagnostic(
    FrameGraph& graph,
    FrameGraphDiagnostic::Code code,
    const std::string& pass,
    const std::string& texture,
    const std::string& message
)
{
    graph.m_Diagnostics.push_back({ code, pass, texture, message });
}

bool HaveSameSizeAndFormat(const FrameGraphTextureDesc& a, const FrameGraphTextureDesc& b)
{
    return a.m_Width == b.m_Width && a.m_Height == b.m_Height && a.m_Format == b.m_Format;
}

FrameGraphLoadOp DeriveLoadOp(const FrameGraphAttachmentDesc& desc)
{
    if (desc.m_KeepsContents)
    {
        return FrameGraphLoadOp::LOAD;
    }
    return desc.m_HasClear ? FrameGraphLoadOp::CLEAR : FrameGraphLoadOp::DONT_CARE;
}
}  // namespace

bool CompileFrameGraph(FrameGraph& graph, FrameGraphPool& pool, core::Allocator frame)
{
    PROFILE_ZONE("render::CompileFrameGraph");
    graph.m_CompiledPasses.clear();
    graph.m_Diagnostics.clear();
    graph.m_Barriers.clear();
    graph.m_Stats = {};
    const u32 passCount = static_cast<u32>(graph.m_Passes.size());
    const u32 textureCount = static_cast<u32>(graph.m_Textures.size());
    graph.m_Stats.m_DeclaredPassCount = passCount;
    for (FrameGraphTextureRecord& t : graph.m_Textures)
    {
        t.m_IsOutput = false;
        t.m_FirstCompiledPass = t.m_LastCompiledPass = t.m_PoolSlot = -1;
    }
    for (FrameGraphBufferRecord& b : graph.m_Buffers)
    {
        b.m_FirstCompiledPass = b.m_LastCompiledPass = -1;
    }
    graph.m_Stats.m_BufferCount = static_cast<u32>(graph.m_Buffers.size());
    for (FrameGraphPassRecord& p : graph.m_Passes)
    {
        p.m_IsCulled = true;
        p.m_CompiledPass = -1;
    }
    for (const FrameGraphTexture outputTexture : graph.m_Outputs)
    {
        if (outputTexture.m_Index < textureCount)
        {
            graph.m_Textures[outputTexture.m_Index].m_IsOutput = true;
        }
    }

    // Temporaries live on `frame` (the per-frame arena in AllocatorMode::PASSED). Every list is reserved once, for the
    // largest pass or the whole graph, so nothing grows inside the loops below.
    u64 largestPassTextureCount = 2;  // depth attachment + readback source
    for (const FrameGraphPassRecord& p : graph.m_Passes)
    {
        const u64 count = p.m_SampledTextures.size() + p.m_StorageReadTextures.size() + p.m_StorageWriteTextures.size() +
                          p.m_ColorAttachments.size() + 2;
        largestPassTextureCount = count > largestPassTextureCount ? count : largestPassTextureCount;
    }
    core::Array<FrameGraphTexture> reads(frame);
    core::Array<FrameGraphTexture> writes(frame);
    core::Array<FrameGraphTexture> earlierWrites(frame);
    core::Array<u32> passesToVisit(frame);
    core::Array<u32> transients(frame);
    if (!core::Reserve(reads, largestPassTextureCount) || !core::Reserve(writes, largestPassTextureCount) ||
        !core::Reserve(earlierWrites, largestPassTextureCount) || !core::Reserve(passesToVisit, passCount) ||
        !core::Reserve(transients, textureCount))
    {
        AddDiagnostic(graph, FrameGraphDiagnostic::Code::OUT_OF_MEMORY, "", "", "out of frame memory while compiling");
        graph.m_Stats.m_ErrorCount = static_cast<u32>(graph.m_Diagnostics.size());
        return false;
    }

    // 0. handles
    bool areHandlesValid = true;
    for (const FrameGraphPassRecord& p : graph.m_Passes)
    {
        CollectReadTextures(p, reads);
        CollectWrittenTextures(p, writes);
        for (const core::Array<FrameGraphTexture>* list : { &reads, &writes })
        {
            for (const FrameGraphTexture t : *list)
            {
                if (t.m_Index >= textureCount)
                {
                    AddDiagnostic
                    (
                        graph,
                        FrameGraphDiagnostic::Code::INVALID_TEXTURE_HANDLE,
                        p.m_Name,
                        "?",
                        "pass uses a texture handle that is not in this frame's graph"
                    );
                    areHandlesValid = false;
                }
            }
        }
    }
    const u32 bufferCount = static_cast<u32>(graph.m_Buffers.size());
    for (const FrameGraphPassRecord& p : graph.m_Passes)
    {
        for (const std::vector<FrameGraphBuffer>* list : { &p.m_ReadBuffers, &p.m_WriteBuffers })
        {
            for (const FrameGraphBuffer b : *list)
            {
                if (b.m_Index >= bufferCount)
                {
                    AddDiagnostic
                    (
                        graph,
                        FrameGraphDiagnostic::Code::INVALID_BUFFER_HANDLE,
                        p.m_Name,
                        "?",
                        "pass uses a buffer handle that is not in this frame's graph"
                    );
                    areHandlesValid = false;
                }
            }
        }
    }
    if (!areHandlesValid)
    {
        graph.m_Stats.m_ErrorCount = static_cast<u32>(graph.m_Diagnostics.size());
        return false;
    }

    // 1. culling: passes that write an output or have a side effect are needed, and so is every earlier writer of what a
    //    needed pass reads (declaration order is the timeline: only writers declared before the reader count).
    for (u32 i = 0; i < passCount; ++i)
    {
        FrameGraphPassRecord& p = graph.m_Passes[i];
        bool needed = p.m_HasSideEffect;
        CollectWrittenTextures(p, writes);
        for (const FrameGraphTexture w : writes)
        {
            needed |= graph.m_Textures[w.m_Index].m_IsOutput;
        }
        needed |= !p.m_WriteBuffers.empty();  // buffers are imported: what a pass writes there outlives the frame
        if (needed)
        {
            p.m_IsCulled = false;
            core::Push(passesToVisit, i);
        }
    }
    while (passesToVisit.m_Count > 0)
    {
        const u32 consumer = passesToVisit[passesToVisit.m_Count - 1];
        --passesToVisit.m_Count;
        CollectReadTextures(graph.m_Passes[consumer], reads);
        for (const FrameGraphTexture r : reads)
        {
            for (u32 producerIndex = 0; producerIndex < consumer; ++producerIndex)
            {
                FrameGraphPassRecord& producer = graph.m_Passes[producerIndex];
                CollectWrittenTextures(producer, writes);
                if (producer.m_IsCulled && Contains(core::AsSpan(writes), r))
                {
                    producer.m_IsCulled = false;
                    core::Push(passesToVisit, producerIndex);
                }
            }
        }
        for (const FrameGraphBuffer r : graph.m_Passes[consumer].m_ReadBuffers)
        {
            for (u32 producerIndex = 0; producerIndex < consumer; ++producerIndex)
            {
                FrameGraphPassRecord& producer = graph.m_Passes[producerIndex];
                if (producer.m_IsCulled && ContainsBuffer(producer.m_WriteBuffers, r))
                {
                    producer.m_IsCulled = false;
                    core::Push(passesToVisit, producerIndex);
                }
            }
        }
    }
    for (const FrameGraphPassRecord& p : graph.m_Passes)
    {
        graph.m_Stats.m_CulledPassCount += p.m_IsCulled ? 1u : 0u;
    }

    // 2. validation: read-before-write and feedback loops
    for (u32 i = 0; i < passCount; ++i)
    {
        const FrameGraphPassRecord& p = graph.m_Passes[i];
        if (p.m_IsCulled)
        {
            continue;
        }
        CollectReadTextures(p, reads);
        CollectWrittenTextures(p, writes);
        for (const FrameGraphTexture r : reads)
        {
            const FrameGraphTextureRecord& texture = graph.m_Textures[r.m_Index];
            bool written = texture.m_IsImported && texture.m_HasContent;
            for (u32 producerIndex = 0; producerIndex < i && !written; ++producerIndex)
            {
                const FrameGraphPassRecord& earlier = graph.m_Passes[producerIndex];
                if (earlier.m_IsCulled)
                {
                    continue;
                }
                CollectWrittenTextures(earlier, earlierWrites);
                written = Contains(core::AsSpan(earlierWrites), r);
            }
            if (!written)
            {
                AddDiagnostic
                (
                    graph,
                    FrameGraphDiagnostic::Code::READ_BEFORE_WRITE,
                    p.m_Name,
                    texture.m_NameStorage,
                    "'" + p.m_Name + "' reads '" + texture.m_NameStorage + "' before any pass writes it"
                );
            }
        }
        for (const FrameGraphTexture s : p.m_SampledTextures)
        {
            if (Contains(core::AsSpan(writes), s))
            {
                AddDiagnostic
                (
                    graph,
                    FrameGraphDiagnostic::Code::FEEDBACK_LOOP,
                    p.m_Name,
                    graph.m_Textures[s.m_Index].m_NameStorage,
                    "'" + p.m_Name + "' samples '" + graph.m_Textures[s.m_Index].m_NameStorage + "' while writing it"
                );
            }
        }
        for (const FrameGraphBuffer r : p.m_ReadBuffers)
        {
            const FrameGraphBufferRecord& buffer = graph.m_Buffers[r.m_Index];
            bool written = buffer.m_HasContent;
            for (u32 producerIndex = 0; producerIndex < i && !written; ++producerIndex)
            {
                const FrameGraphPassRecord& earlier = graph.m_Passes[producerIndex];
                written = !earlier.m_IsCulled && ContainsBuffer(earlier.m_WriteBuffers, r);
            }
            if (!written)
            {
                AddDiagnostic
                (
                    graph,
                    FrameGraphDiagnostic::Code::READ_BEFORE_WRITE,
                    p.m_Name,
                    buffer.m_NameStorage,
                    "'" + p.m_Name + "' reads buffer '" + buffer.m_NameStorage + "' before any pass writes it"
                );
            }
            if (ContainsBuffer(p.m_WriteBuffers, r) && p.m_Type == FrameGraphPassType::RENDER)
            {
                AddDiagnostic
                (
                    graph,
                    FrameGraphDiagnostic::Code::FEEDBACK_LOOP,
                    p.m_Name,
                    buffer.m_NameStorage,
                    "render pass '" + p.m_Name + "' reads and writes buffer '" + buffer.m_NameStorage + "'"
                );
            }
        }
    }
    if (!graph.m_Diagnostics.empty())
    {
        graph.m_Stats.m_ErrorCount = static_cast<u32>(graph.m_Diagnostics.size());
        return false;
    }

    // 3. render pass groups: adjacent passes with the same attachments become one render pass when the later one keeps what the
    //    earlier drew (loads, no clear) and samples none of the attachments (a sample needs the result resolved first).
    for (u32 i = 0; i < passCount; ++i)
    {
        FrameGraphPassRecord& p = graph.m_Passes[i];
        if (p.m_IsCulled)
        {
            continue;
        }
        if (p.m_Type == FrameGraphPassType::COPY)
        {
            FrameGraphCompiledPass compiledPass;
            compiledPass.m_Type = FrameGraphPassType::COPY;
            compiledPass.m_DeclaredPasses.push_back(i);
            compiledPass.m_ReadbackSource = p.m_ReadbackSource;
            const FrameGraphTextureDesc& readbackDesc = graph.m_Textures[p.m_ReadbackSource.m_Index].m_Desc;
            compiledPass.m_Width = readbackDesc.m_Width;
            compiledPass.m_Height = readbackDesc.m_Height;
            p.m_CompiledPass = static_cast<i32>(graph.m_CompiledPasses.size());
            graph.m_CompiledPasses.push_back(std::move(compiledPass));
            ++graph.m_Stats.m_CopyPassCount;
            continue;
        }
        if (p.m_Type == FrameGraphPassType::COMPUTE || p.m_Type == FrameGraphPassType::TRANSFER)
        {
            // Never merged: the callback records its own work between the render passes around it.
            FrameGraphCompiledPass compiledPass;
            compiledPass.m_Type = p.m_Type;
            compiledPass.m_DeclaredPasses.push_back(i);
            compiledPass.m_SampledTextures = p.m_SampledTextures;
            p.m_CompiledPass = static_cast<i32>(graph.m_CompiledPasses.size());
            graph.m_CompiledPasses.push_back(std::move(compiledPass));
            if (p.m_Type == FrameGraphPassType::COMPUTE)
            {
                ++graph.m_Stats.m_ComputePassCount;
            }
            else
            {
                ++graph.m_Stats.m_TransferPassCount;
            }
            continue;
        }
        bool merged = false;
        if (!graph.m_CompiledPasses.empty() && graph.m_CompiledPasses.back().m_Type == FrameGraphPassType::RENDER)
        {
            FrameGraphCompiledPass& lastCompiledPass = graph.m_CompiledPasses.back();
            const FrameGraphPassRecord& firstPass = graph.m_Passes[lastCompiledPass.m_DeclaredPasses.front()];
            bool hasSameAttachments = firstPass.m_ColorAttachments.size() == p.m_ColorAttachments.size() &&
                                      SameTexture(firstPass.m_DepthAttachment.m_Texture, p.m_DepthAttachment.m_Texture);
            bool keepsContents =
                IsValid(p.m_DepthAttachment.m_Texture) ? p.m_DepthAttachment.m_Desc.m_KeepsContents : true;
            for (size_t c = 0; hasSameAttachments && c < p.m_ColorAttachments.size(); ++c)
            {
                hasSameAttachments =
                    SameTexture(firstPass.m_ColorAttachments[c].m_Texture, p.m_ColorAttachments[c].m_Texture);
                keepsContents &= p.m_ColorAttachments[c].m_Desc.m_KeepsContents;
            }
            bool samplesAttachment = false;
            for (const FrameGraphTexture s : p.m_SampledTextures)
            {
                for (const FrameGraphAttachment& c : firstPass.m_ColorAttachments)
                {
                    samplesAttachment |= SameTexture(s, c.m_Texture);
                }
                samplesAttachment |= SameTexture(s, firstPass.m_DepthAttachment.m_Texture);
            }
            if (hasSameAttachments && keepsContents && !samplesAttachment)
            {
                lastCompiledPass.m_DeclaredPasses.push_back(i);
                for (const FrameGraphTexture s : p.m_SampledTextures)
                {
                    if (!Contains(lastCompiledPass.m_SampledTextures, s))
                    {
                        lastCompiledPass.m_SampledTextures.push_back(s);
                    }
                }
                p.m_CompiledPass = static_cast<i32>(graph.m_CompiledPasses.size() - 1);
                ++graph.m_Stats.m_MergedPassCount;
                merged = true;
            }
        }
        if (!merged)
        {
            FrameGraphCompiledPass compiledPass;
            compiledPass.m_Type = FrameGraphPassType::RENDER;
            compiledPass.m_DeclaredPasses.push_back(i);
            compiledPass.m_SampledTextures = p.m_SampledTextures;
            for (const FrameGraphAttachment& c : p.m_ColorAttachments)
            {
                compiledPass.m_ColorAttachments.push_back
                (
                    { c.m_Texture, DeriveLoadOp(c.m_Desc), FrameGraphStoreOp::DONT_CARE, c.m_Desc.m_ClearValue }
                );
            }
            if (IsValid(p.m_DepthAttachment.m_Texture))
            {
                compiledPass.m_HasDepth = true;
                compiledPass.m_DepthAttachment = { p.m_DepthAttachment.m_Texture,
                                                   DeriveLoadOp(p.m_DepthAttachment.m_Desc),
                                                   FrameGraphStoreOp::DONT_CARE,
                                                   p.m_DepthAttachment.m_Desc.m_ClearValue };
            }
            const FrameGraphTexture sizeSource = !compiledPass.m_ColorAttachments.empty()
                                                     ? compiledPass.m_ColorAttachments[0].m_Texture
                                                     : compiledPass.m_DepthAttachment.m_Texture;
            if (IsValid(sizeSource))
            {
                compiledPass.m_Width = graph.m_Textures[sizeSource.m_Index].m_Desc.m_Width;
                compiledPass.m_Height = graph.m_Textures[sizeSource.m_Index].m_Desc.m_Height;
            }
            p.m_CompiledPass = static_cast<i32>(graph.m_CompiledPasses.size());
            graph.m_CompiledPasses.push_back(std::move(compiledPass));
            ++graph.m_Stats.m_RenderPassCount;
        }
    }

    // 4. lifetimes in groups: from the first group that touches a texture to the last
    for (u32 i = 0; i < passCount; ++i)
    {
        const FrameGraphPassRecord& p = graph.m_Passes[i];
        if (p.m_IsCulled)
        {
            continue;
        }
        CollectReadTextures(p, reads);
        CollectWrittenTextures(p, writes);
        for (const core::Array<FrameGraphTexture>* list : { &reads, &writes })
        {
            for (const FrameGraphTexture t : *list)
            {
                FrameGraphTextureRecord& texture = graph.m_Textures[t.m_Index];
                texture.m_FirstCompiledPass = texture.m_FirstCompiledPass < 0
                                                  ? p.m_CompiledPass
                                                  : std::min(texture.m_FirstCompiledPass, p.m_CompiledPass);
                texture.m_LastCompiledPass = std::max(texture.m_LastCompiledPass, p.m_CompiledPass);
            }
        }
    }
    // A readback source lives to the end of the frame: the copy to the CPU is recorded in EndFrame, after every pass, so a
    // later pass that took over its pool slot (or its aliased memory) would overwrite the pixels before they are copied.
    const i32 lastCompiledPass = static_cast<i32>(graph.m_CompiledPasses.size()) - 1;
    for (u32 i = 0; i < passCount; ++i)
    {
        const FrameGraphPassRecord& p = graph.m_Passes[i];
        if (!p.m_IsCulled && p.m_Type == FrameGraphPassType::COPY && IsValid(p.m_ReadbackSource))
        {
            graph.m_Textures[p.m_ReadbackSource.m_Index].m_LastCompiledPass = lastCompiledPass;
        }
    }

    for (u32 i = 0; i < passCount; ++i)
    {
        const FrameGraphPassRecord& p = graph.m_Passes[i];
        if (p.m_IsCulled)
        {
            continue;
        }
        for (const std::vector<FrameGraphBuffer>* list : { &p.m_ReadBuffers, &p.m_WriteBuffers })
        {
            for (const FrameGraphBuffer b : *list)
            {
                FrameGraphBufferRecord& buffer = graph.m_Buffers[b.m_Index];
                buffer.m_FirstCompiledPass = buffer.m_FirstCompiledPass < 0
                                                 ? p.m_CompiledPass
                                                 : std::min(buffer.m_FirstCompiledPass, p.m_CompiledPass);
                buffer.m_LastCompiledPass = std::max(buffer.m_LastCompiledPass, p.m_CompiledPass);
            }
        }
    }

    // 5. attachment ops: loads came from the declarations; a store is needed when the result is used afterwards or leaves the
    //    graph (an output, or any imported texture: it lives outside), otherwise it stays in tile memory
    for (u32 g = 0; g < graph.m_CompiledPasses.size(); ++g)
    {
        FrameGraphCompiledPass& compiledPass = graph.m_CompiledPasses[g];
        if (compiledPass.m_Type != FrameGraphPassType::RENDER)
        {
            continue;
        }
        const auto deriveStoreOp = [&](FrameGraphAttachmentPlan& attachment)
        {
            const FrameGraphTextureRecord& texture = graph.m_Textures[attachment.m_Texture.m_Index];
            bool usedLater = texture.m_IsOutput || texture.m_IsImported;
            for (u32 later = g + 1; later < graph.m_CompiledPasses.size() && !usedLater; ++later)
            {
                for (const u32 passIndex : graph.m_CompiledPasses[later].m_DeclaredPasses)
                {
                    CollectReadTextures(graph.m_Passes[passIndex], reads);
                    usedLater |= Contains(core::AsSpan(reads), attachment.m_Texture);
                }
            }
            attachment.m_StoreOp = usedLater ? FrameGraphStoreOp::STORE : FrameGraphStoreOp::DONT_CARE;
            const u64 bytes = TextureBytes(texture.m_Desc);
            graph.m_Stats.m_AttachmentBytes +=
                (attachment.m_LoadOp == FrameGraphLoadOp::LOAD ? bytes : 0) + (usedLater ? bytes : 0);
        };
        for (FrameGraphAttachmentPlan& c : compiledPass.m_ColorAttachments)
        {
            deriveStoreOp(c);
        }
        if (compiledPass.m_HasDepth)
        {
            deriveStoreOp(compiledPass.m_DepthAttachment);
        }
    }

    // 6. pool slots for transients: sorted by first use, a slot is reusable once its previous user's last group has passed
    //    and the description (format, size) is equal
    for (FrameGraphPoolSlot& slot : pool.m_Slots)
    {
        slot.m_BusyUntilCompiledPass = -1;
        slot.m_UseCountThisFrame = 0;
    }
    for (u32 t = 0; t < textureCount; ++t)
    {
        if (!graph.m_Textures[t].m_IsImported && graph.m_Textures[t].m_FirstCompiledPass >= 0)
        {
            core::Push(transients, t);
        }
    }
    std::stable_sort
    (
        transients.begin(),
        transients.end(),  // std::stable_sort takes its merge buffer from operator new, not from `frame`
        [&](u32 a, u32 b)
        {
            return graph.m_Textures[a].m_FirstCompiledPass < graph.m_Textures[b].m_FirstCompiledPass;
        }
    );
    for (const u32 t : transients)
    {
        FrameGraphTextureRecord& texture = graph.m_Textures[t];
        graph.m_Stats.m_TransientBytes += TextureBytes(texture.m_Desc);
        ++graph.m_Stats.m_TransientTextureCount;
        i32 chosen = -1;
        for (size_t s = 0; s < pool.m_Slots.size() && chosen < 0; ++s)
        {
            const FrameGraphPoolSlot& slot = pool.m_Slots[s];
            if (slot.m_IsAlive && slot.m_BusyUntilCompiledPass < texture.m_FirstCompiledPass &&
                HaveSameSizeAndFormat(slot.m_Desc, texture.m_Desc))
            {
                chosen = static_cast<i32>(s);
            }
        }
        for (size_t s = 0; s < pool.m_Slots.size() && chosen < 0; ++s)
        {
            if (!pool.m_Slots[s].m_IsAlive)  // a released slot: take it over
            {
                chosen = static_cast<i32>(s);
            }
        }
        if (chosen < 0)
        {
            pool.m_Slots.emplace_back();
            chosen = static_cast<i32>(pool.m_Slots.size() - 1);
        }
        FrameGraphPoolSlot& slot = pool.m_Slots[static_cast<size_t>(chosen)];
        slot.m_Desc = texture.m_Desc;
        slot.m_IsAlive = true;
        slot.m_BusyUntilCompiledPass = texture.m_LastCompiledPass;
        ++slot.m_UseCountThisFrame;
        texture.m_PoolSlot = chosen;
    }
    for (FrameGraphPoolSlot& slot : pool.m_Slots)
    {
        if (slot.m_IsAlive)
        {
            slot.m_IdleFrames = slot.m_UseCountThisFrame > 0 ? 0 : slot.m_IdleFrames + 1;
            if (slot.m_UseCountThisFrame > 0)
            {
                ++graph.m_Stats.m_UsedPoolSlotCount;
                graph.m_Stats.m_PoolBytesUsed += TextureBytes(slot.m_Desc);
            }
        }
    }

    // 7. barriers: walk the passes in order, remember per resource its last writer and the readers since, and record what the
    //    order owes (only between different compiled passes: passes merged into one render pass share their memory)
    struct ResourceState
    {
        i32 m_LastWriter = -1;
        std::vector<u32> m_ReadersSinceWrite;
    };
    std::vector<ResourceState> textureStates(textureCount);
    std::vector<ResourceState> bufferStates(graph.m_Buffers.size());
    const auto note = [&](bool isBuffer, u32 resource, i32 compiledPass, bool isWrite)
    {
        ResourceState& state = isBuffer ? bufferStates[resource] : textureStates[resource];
        const auto addBarrier = [&](i32 from, FrameGraphHazard hazard)
        {
            if (from >= 0 && from != compiledPass)
            {
                graph.m_Barriers.push_back
                (
                    { isBuffer, resource, static_cast<u32>(from), static_cast<u32>(compiledPass), hazard }
                );
            }
        };
        if (!isWrite)
        {
            addBarrier(state.m_LastWriter, FrameGraphHazard::READ_AFTER_WRITE);
            state.m_ReadersSinceWrite.push_back(static_cast<u32>(compiledPass));
            return;
        }
        for (const u32 reader : state.m_ReadersSinceWrite)
        {
            addBarrier(static_cast<i32>(reader), FrameGraphHazard::WRITE_AFTER_READ);
        }
        if (state.m_ReadersSinceWrite.empty())
        {
            addBarrier(state.m_LastWriter, FrameGraphHazard::WRITE_AFTER_WRITE);
        }
        state.m_LastWriter = compiledPass;
        state.m_ReadersSinceWrite.clear();
    };
    for (u32 i = 0; i < passCount; ++i)
    {
        const FrameGraphPassRecord& p = graph.m_Passes[i];
        if (p.m_IsCulled)
        {
            continue;
        }
        CollectReadTextures(p, reads);
        for (const FrameGraphTexture t : reads)
        {
            note(false, t.m_Index, p.m_CompiledPass, false);
        }
        for (const FrameGraphBuffer b : p.m_ReadBuffers)
        {
            note(true, b.m_Index, p.m_CompiledPass, false);
        }
        CollectWrittenTextures(p, writes);
        for (const FrameGraphTexture t : writes)
        {
            note(false, t.m_Index, p.m_CompiledPass, true);
        }
        for (const FrameGraphBuffer b : p.m_WriteBuffers)
        {
            note(true, b.m_Index, p.m_CompiledPass, true);
        }
    }
    graph.m_Stats.m_BarrierCount = static_cast<u32>(graph.m_Barriers.size());
    graph.m_IsCompiled = true;
    return true;
}

std::vector<u32> TrimPool(FrameGraphPool& pool)
{
    std::vector<u32> released;
    for (u32 s = 0; s < pool.m_Slots.size(); ++s)
    {
        FrameGraphPoolSlot& slot = pool.m_Slots[s];
        if (slot.m_IsAlive && slot.m_IdleFrames > FRAME_GRAPH_POOL_IDLE_FRAMES)
        {
            slot.m_IsAlive = false;
            slot.m_Desc = {};
            released.push_back(s);
        }
    }
    return released;
}

// ------------------------------------------------------------------------------------------------ looking at it
FrameGraphDebugView BuildDebugView(const FrameGraph& graph)
{
    FrameGraphDebugView view;
    view.m_Stats = graph.m_Stats;
    view.m_Diagnostics = graph.m_Diagnostics;
    core::Array<FrameGraphTexture> list(core::HeapAllocator());
    for (const FrameGraphPassRecord& passRecord : graph.m_Passes)
    {
        FrameGraphDebugPass debugPass;
        debugPass.m_Name = passRecord.m_Name;
        debugPass.m_Type = passRecord.m_Type;
        debugPass.m_IsCulled = passRecord.m_IsCulled;
        debugPass.m_CompiledPass = passRecord.m_CompiledPass;
        if (passRecord.m_CompiledPass >= 0 &&
            static_cast<size_t>(passRecord.m_CompiledPass) < graph.m_CompiledPasses.size())
        {
            debugPass.m_IsMergedIntoEarlier =
                graph.m_CompiledPasses[static_cast<size_t>(passRecord.m_CompiledPass)].m_DeclaredPasses.front() !=
                static_cast<u32>(&passRecord - graph.m_Passes.data());
        }
        CollectWrittenTextures(passRecord, list);
        for (const FrameGraphTexture textureRecord : list)
        {
            if (textureRecord.m_Index < graph.m_Textures.size())
            {
                debugPass.m_Writes.push_back(graph.m_Textures[textureRecord.m_Index].m_NameStorage);
            }
        }
        for (const FrameGraphBuffer bufferRecord : passRecord.m_WriteBuffers)
        {
            if (bufferRecord.m_Index < graph.m_Buffers.size())
            {
                debugPass.m_Writes.push_back(graph.m_Buffers[bufferRecord.m_Index].m_NameStorage);
            }
        }
        CollectReadTextures(passRecord, list);
        for (const FrameGraphTexture textureRecord : list)
        {
            if (textureRecord.m_Index < graph.m_Textures.size())
            {
                debugPass.m_Reads.push_back(graph.m_Textures[textureRecord.m_Index].m_NameStorage);
            }
        }
        for (const FrameGraphBuffer bufferRecord : passRecord.m_ReadBuffers)
        {
            if (bufferRecord.m_Index < graph.m_Buffers.size())
            {
                debugPass.m_Reads.push_back(graph.m_Buffers[bufferRecord.m_Index].m_NameStorage);
            }
        }
        view.m_Passes.push_back(std::move(debugPass));
    }
    for (size_t i = 0; i < graph.m_Textures.size(); ++i)
    {
        const FrameGraphTextureRecord& textureRecord = graph.m_Textures[i];
        FrameGraphDebugTexture r;
        r.m_Name = textureRecord.m_NameStorage;
        r.m_Width = textureRecord.m_Desc.m_Width;
        r.m_Height = textureRecord.m_Desc.m_Height;
        r.m_Format = textureRecord.m_Desc.m_Format;
        r.m_Bytes = TextureBytes(textureRecord.m_Desc);
        r.m_IsImported = textureRecord.m_IsImported;
        r.m_IsOutput = textureRecord.m_IsOutput;
        r.m_FirstCompiledPass = textureRecord.m_FirstCompiledPass;
        r.m_LastCompiledPass = textureRecord.m_LastCompiledPass;
        r.m_PoolSlot = textureRecord.m_PoolSlot;
        if (textureRecord.m_PoolSlot >= 0)
        {
            for (size_t j = 0; j < graph.m_Textures.size(); ++j)
            {
                if (j != i && graph.m_Textures[j].m_PoolSlot == textureRecord.m_PoolSlot)
                {
                    r.m_SharesSlotWith.push_back(graph.m_Textures[j].m_NameStorage);
                }
            }
        }
        view.m_Textures.push_back(std::move(r));
    }
    for (const FrameGraphBufferRecord& bufferRecord : graph.m_Buffers)
    {
        view.m_Buffers.push_back({ bufferRecord.m_NameStorage,
                                   bufferRecord.m_Desc.m_Size,
                                   bufferRecord.m_HasContent,
                                   bufferRecord.m_FirstCompiledPass,
                                   bufferRecord.m_LastCompiledPass });
    }
    for (const FrameGraphBarrier& barrier : graph.m_Barriers)
    {
        const std::string& name = barrier.m_IsBuffer ? graph.m_Buffers[barrier.m_Resource].m_NameStorage
                                                     : graph.m_Textures[barrier.m_Resource].m_NameStorage;
        view.m_Barriers.push_back
        (
            { name, barrier.m_IsBuffer, barrier.m_FromCompiledPass, barrier.m_ToCompiledPass, barrier.m_Hazard }
        );
    }
    for (const FrameGraphCompiledPass& compiledPass : graph.m_CompiledPasses)
    {
        FrameGraphDebugCompiledPass debugCompiledPass;
        debugCompiledPass.m_Type = compiledPass.m_Type;
        for (const u32 passRecord : compiledPass.m_DeclaredPasses)
        {
            debugCompiledPass.m_PassNames.push_back(graph.m_Passes[passRecord].m_Name);
        }
        const auto addAttachment = [&](const FrameGraphAttachmentPlan& a)
        {
            const FrameGraphTextureRecord& textureRecord = graph.m_Textures[a.m_Texture.m_Index];
            const u64 bytes = TextureBytes(textureRecord.m_Desc);
            debugCompiledPass.m_Attachments.push_back({ textureRecord.m_NameStorage,
                                                        a.m_LoadOp,
                                                        a.m_StoreOp,
                                                        (a.m_LoadOp == FrameGraphLoadOp::LOAD ? bytes : 0) +
                                                            (a.m_StoreOp == FrameGraphStoreOp::STORE ? bytes : 0) });
        };
        for (const FrameGraphAttachmentPlan& c : compiledPass.m_ColorAttachments)
        {
            addAttachment(c);
        }
        if (compiledPass.m_HasDepth)
        {
            addAttachment(compiledPass.m_DepthAttachment);
        }
        view.m_CompiledPasses.push_back(std::move(debugCompiledPass));
    }
    return view;
}

std::string DescribeFrameGraph(const FrameGraph& graph)
{
    const FrameGraphDebugView view = BuildDebugView(graph);
    std::string out;
    char line[320];
    for (const FrameGraphDebugPass& p : view.m_Passes)
    {
        std::snprintf
        (
            line,
            sizeof line,
            "pass %-14s %s%s",
            p.m_Name.c_str(),
            p.m_IsCulled ? "CULLED" : "run   ",
            p.m_IsMergedIntoEarlier ? " (merged)" : ""
        );
        out += line;
        if (!p.m_IsCulled && p.m_CompiledPass >= 0)
        {
            std::snprintf
            (
                line,
                sizeof line,
                " %s %d",
                PassTypeName(view.m_CompiledPasses[static_cast<size_t>(p.m_CompiledPass)].m_Type),
                p.m_CompiledPass
            );
            out += line;
        }
        out += "  writes:";
        for (const std::string& w : p.m_Writes)
        {
            out += " " + w;
        }
        out += "  reads:";
        for (const std::string& r : p.m_Reads)
        {
            out += " " + r;
        }
        out += "\n";
    }
    for (size_t g = 0; g < view.m_CompiledPasses.size(); ++g)
    {
        const FrameGraphDebugCompiledPass& group = view.m_CompiledPasses[g];
        std::snprintf(line, sizeof line, "%s %zu:", PassTypeName(group.m_Type), g);
        out += line;
        for (const FrameGraphDebugCompiledPass::Attachment& a : group.m_Attachments)
        {
            std::snprintf
            (
                line,
                sizeof line,
                " [%s load %s store %s %llu B]",
                a.m_TextureName.c_str(),
                LoadOpName(a.m_LoadOp),
                StoreOpName(a.m_StoreOp),
                static_cast<unsigned long long>(a.m_Bytes)
            );
            out += line;
        }
        out += "\n";
    }
    for (const FrameGraphDebugTexture& r : view.m_Textures)
    {
        std::snprintf
        (
            line,
            sizeof line,
            "texture %-12s %ux%u %-7s %s groups [%d..%d] slot %d",
            r.m_Name.c_str(),
            r.m_Width,
            r.m_Height,
            TextureFormatName(r.m_Format),
            r.m_IsImported ? "imported " : "transient",
            r.m_FirstCompiledPass,
            r.m_LastCompiledPass,
            r.m_PoolSlot
        );
        out += line;
        for (const std::string& other : r.m_SharesSlotWith)
        {
            out += " shares with " + other;
        }
        out += "\n";
    }
    for (const FrameGraphDebugBuffer& b : view.m_Buffers)
    {
        std::snprintf
        (
            line,
            sizeof line,
            "buffer  %-12s %llu B  groups [%d..%d]%s\n",
            b.m_Name.c_str(),
            static_cast<unsigned long long>(b.m_Size),
            b.m_FirstCompiledPass,
            b.m_LastCompiledPass,
            b.m_HasContent ? "  has content" : ""
        );
        out += line;
    }
    for (const FrameGraphDebugBarrier& b : view.m_Barriers)
    {
        std::snprintf
        (
            line,
            sizeof line,
            "barrier %s %s: group %u -> %u (%s)\n",
            b.m_IsBuffer ? "buffer " : "texture",
            b.m_ResourceName.c_str(),
            b.m_FromCompiledPass,
            b.m_ToCompiledPass,
            HazardName(b.m_Hazard)
        );
        out += line;
    }
    const FrameGraphStats& stats = view.m_Stats;
    std::snprintf
    (
        line,
        sizeof line,
        "%u passes (%u culled, %u merged) -> %u render passes + %u copies + %u compute + %u transfer, %u barriers, "
        "attachment traffic %llu B, transient %llu B -> pool %llu B in %u slots, %u errors\n",
        stats.m_DeclaredPassCount,
        stats.m_CulledPassCount,
        stats.m_MergedPassCount,
        stats.m_RenderPassCount,
        stats.m_CopyPassCount,
        stats.m_ComputePassCount,
        stats.m_TransferPassCount,
        stats.m_BarrierCount,
        static_cast<unsigned long long>(stats.m_AttachmentBytes),
        static_cast<unsigned long long>(stats.m_TransientBytes),
        static_cast<unsigned long long>(stats.m_PoolBytesUsed),
        stats.m_UsedPoolSlotCount,
        stats.m_ErrorCount
    );
    out += line;
    for (const FrameGraphDiagnostic& d : view.m_Diagnostics)
    {
        out += "ERROR: " + d.m_Message + "\n";
    }
    return out;
}
}  // namespace render
