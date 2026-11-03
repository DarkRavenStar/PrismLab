// source/render/framegraph/framegraph.cpp
// Frame graph: declaration, compile (cull, validate, merge, ops, lifetimes, pool slots) and the debug view.
#include "framegraph.h"

#include <algorithm>
#include <cstdio>

#include <profile/Profile.h>

namespace render
{
u32 FgBytesPerPixel(FgFormat format)
{
    switch (format)
    {
        case FgFormat::RGBA8:
            return 4;
        case FgFormat::RGBA16F:
            return 8;
        case FgFormat::RGBA32F:
            return 16;
        case FgFormat::D32F:
            return 4;
    }
    return 4;
}

bool FgIsDepth(FgFormat format)
{
    return format == FgFormat::D32F;
}

const char* FgFormatName(FgFormat format)
{
    switch (format)
    {
        case FgFormat::RGBA8:
            return "RGBA8";
        case FgFormat::RGBA16F:
            return "RGBA16F";
        case FgFormat::RGBA32F:
            return "RGBA32F";
        case FgFormat::D32F:
            return "D32F";
    }
    return "?";
}

const char* FgLoadOpName(FgLoadOp op)
{
    switch (op)
    {
        case FgLoadOp::LOAD:
            return "LOAD";
        case FgLoadOp::CLEAR:
            return "CLEAR";
        case FgLoadOp::DONT_CARE:
            return "DONT_CARE";
    }
    return "?";
}

const char* FgStoreOpName(FgStoreOp op)
{
    return op == FgStoreOp::STORE ? "STORE" : "DONT_CARE";
}

// ------------------------------------------------------------------------------------------------ declaring
void FgReset(FrameGraph& graph)
{
    graph = FrameGraph{};
}

namespace
{
FgTexture AddTexture(FrameGraph& graph, const FgTextureDesc& desc, bool imported, bool hasContent, u64 userData)
{
    FgTextureRecord record;
    record.m_NameStorage = desc.m_Name ? desc.m_Name : "";
    record.m_Desc = desc;
    record.m_Desc.m_Name = record.m_NameStorage.c_str();
    record.m_Imported = imported;
    record.m_HasContent = hasContent;
    record.m_UserData = userData;
    graph.m_Textures.push_back(std::move(record));
    // The std::string moved with the record: point the name at its final home (vector growth moves all of them).
    for (FgTextureRecord& r : graph.m_Textures)
    {
        r.m_Desc.m_Name = r.m_NameStorage.c_str();
    }
    return { static_cast<u32>(graph.m_Textures.size() - 1) };
}

bool SameTexture(FgTexture a, FgTexture b)
{
    return a.m_Index == b.m_Index;
}
}  // namespace

FgTexture FgImport(FrameGraph& graph, const FgTextureDesc& desc, bool hasContent, u64 userData)
{
    return AddTexture(graph, desc, true, hasContent, userData);
}

void FgMarkOutput(FrameGraph& graph, FgTexture texture)
{
    graph.m_Outputs.push_back(texture);
}

void FgAddPass(
    FrameGraph& graph,
    const char* name,
    const std::function<void(FgPassBuilder&)>& setup,
    FgExecuteFn execute
)
{
    FgPassRecord pass;
    pass.m_Name = name;
    pass.m_Execute = std::move(execute);
    graph.m_Passes.push_back(std::move(pass));
    FgPassBuilder builder = { .m_Graph = &graph, .m_Pass = static_cast<u32>(graph.m_Passes.size() - 1) };
    setup(builder);
}

FgTexture FgCreate(FgPassBuilder& builder, const FgTextureDesc& desc)
{
    const FgTexture texture = AddTexture(*builder.m_Graph, desc, false, false, 0);
    builder.m_Graph->m_Passes[builder.m_Pass].m_Created.push_back(texture);
    return texture;
}

void FgWriteColor(FgPassBuilder& builder, FgTexture texture, const FgAttachmentDecl& decl)
{
    builder.m_Graph->m_Passes[builder.m_Pass].m_Colors.push_back({ texture, decl });
}

void FgWriteDepth(FgPassBuilder& builder, FgTexture texture, const FgAttachmentDecl& decl)
{
    builder.m_Graph->m_Passes[builder.m_Pass].m_Depth = { texture, decl };
}

void FgSample(FgPassBuilder& builder, FgTexture texture)
{
    builder.m_Graph->m_Passes[builder.m_Pass].m_Sampled.push_back(texture);
}

void FgReadback(FgPassBuilder& builder, FgTexture texture)
{
    FgPassRecord& pass = builder.m_Graph->m_Passes[builder.m_Pass];
    pass.m_Kind = FgPassKind::COPY;
    pass.m_ReadbackSource = texture;
    pass.m_SideEffect = true;  // the CPU wants the pixels: the pass and its producers are never culled
}

void FgSideEffect(FgPassBuilder& builder)
{
    builder.m_Graph->m_Passes[builder.m_Pass].m_SideEffect = true;
}

// ------------------------------------------------------------------------------------------------ compiling
namespace
{
// Textures a pass reads (their contents matter to it).
void ReadsOf(const FgPassRecord& pass, std::vector<FgTexture>& out)
{
    out.clear();
    for (const FgTexture t : pass.m_Sampled)
    {
        out.push_back(t);
    }
    for (const FgAttachmentUse& c : pass.m_Colors)
    {
        if (c.m_Decl.m_LoadPrevious)
        {
            out.push_back(c.m_Texture);
        }
    }
    if (FgIsValid(pass.m_Depth.m_Texture) && pass.m_Depth.m_Decl.m_LoadPrevious)
    {
        out.push_back(pass.m_Depth.m_Texture);
    }
    if (FgIsValid(pass.m_ReadbackSource))
    {
        out.push_back(pass.m_ReadbackSource);
    }
}

// Textures a pass writes.
void WritesOf(const FgPassRecord& pass, std::vector<FgTexture>& out)
{
    out.clear();
    for (const FgAttachmentUse& c : pass.m_Colors)
    {
        out.push_back(c.m_Texture);
    }
    if (FgIsValid(pass.m_Depth.m_Texture))
    {
        out.push_back(pass.m_Depth.m_Texture);
    }
}

bool Contains(const std::vector<FgTexture>& list, FgTexture texture)
{
    for (const FgTexture t : list)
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
    FgDiagnostic::Code code,
    const std::string& pass,
    const std::string& texture,
    const std::string& message
)
{
    graph.m_Diagnostics.push_back({ code, pass, texture, message });
}

bool SameDesc(const FgTextureDesc& a, const FgTextureDesc& b)
{
    return a.m_Width == b.m_Width && a.m_Height == b.m_Height && a.m_Format == b.m_Format;
}

FgLoadOp DeriveLoad(const FgAttachmentDecl& decl)
{
    if (decl.m_LoadPrevious)
    {
        return FgLoadOp::LOAD;
    }
    return decl.m_HasClear ? FgLoadOp::CLEAR : FgLoadOp::DONT_CARE;
}
}  // namespace

bool FgCompile(FrameGraph& graph, FgPool& pool)
{
    PROFILE_ZONE("render::FgCompile");
    graph.m_Groups.clear();
    graph.m_Diagnostics.clear();
    graph.m_Stats = {};
    const u32 passCount = static_cast<u32>(graph.m_Passes.size());
    const u32 textureCount = static_cast<u32>(graph.m_Textures.size());
    graph.m_Stats.m_PassesDeclared = passCount;
    for (FgTextureRecord& t : graph.m_Textures)
    {
        t.m_Output = false;
        t.m_FirstGroup = t.m_LastGroup = t.m_Slot = -1;
    }
    for (FgPassRecord& p : graph.m_Passes)
    {
        p.m_Culled = true;
        p.m_Group = -1;
    }
    for (const FgTexture out : graph.m_Outputs)
    {
        if (out.m_Index < textureCount)
        {
            graph.m_Textures[out.m_Index].m_Output = true;
        }
    }

    // 0. handles
    std::vector<FgTexture> reads;
    std::vector<FgTexture> writes;
    bool handlesOk = true;
    for (const FgPassRecord& p : graph.m_Passes)
    {
        ReadsOf(p, reads);
        WritesOf(p, writes);
        for (const std::vector<FgTexture>* list : { &reads, &writes })
        {
            for (const FgTexture t : *list)
            {
                if (t.m_Index >= textureCount)
                {
                    AddDiagnostic
                    (
                        graph,
                        FgDiagnostic::Code::BAD_TEXTURE,
                        p.m_Name,
                        "?",
                        "pass uses a texture handle that is not in this frame's graph"
                    );
                    handlesOk = false;
                }
            }
        }
    }
    if (!handlesOk)
    {
        graph.m_Stats.m_Errors = static_cast<u32>(graph.m_Diagnostics.size());
        return false;
    }

    // 1. culling: passes that write an output or have a side effect are needed, and so is every earlier writer of what a
    //    needed pass reads (declaration order is the timeline: only writers declared before the reader count).
    std::vector<u32> work;
    for (u32 i = 0; i < passCount; ++i)
    {
        FgPassRecord& p = graph.m_Passes[i];
        bool needed = p.m_SideEffect;
        WritesOf(p, writes);
        for (const FgTexture w : writes)
        {
            needed |= graph.m_Textures[w.m_Index].m_Output;
        }
        if (needed)
        {
            p.m_Culled = false;
            work.push_back(i);
        }
    }
    while (!work.empty())
    {
        const u32 consumer = work.back();
        work.pop_back();
        ReadsOf(graph.m_Passes[consumer], reads);
        for (const FgTexture r : reads)
        {
            for (u32 q = 0; q < consumer; ++q)
            {
                FgPassRecord& producer = graph.m_Passes[q];
                WritesOf(producer, writes);
                if (producer.m_Culled && Contains(writes, r))
                {
                    producer.m_Culled = false;
                    work.push_back(q);
                }
            }
        }
    }
    for (const FgPassRecord& p : graph.m_Passes)
    {
        graph.m_Stats.m_PassesCulled += p.m_Culled ? 1u : 0u;
    }

    // 2. validation: read-before-write and feedback loops
    for (u32 i = 0; i < passCount; ++i)
    {
        const FgPassRecord& p = graph.m_Passes[i];
        if (p.m_Culled)
        {
            continue;
        }
        ReadsOf(p, reads);
        WritesOf(p, writes);
        for (const FgTexture r : reads)
        {
            const FgTextureRecord& texture = graph.m_Textures[r.m_Index];
            bool written = texture.m_Imported && texture.m_HasContent;
            for (u32 q = 0; q < i && !written; ++q)
            {
                const FgPassRecord& earlier = graph.m_Passes[q];
                if (earlier.m_Culled)
                {
                    continue;
                }
                std::vector<FgTexture> earlierWrites;
                WritesOf(earlier, earlierWrites);
                written = Contains(earlierWrites, r);
            }
            if (!written)
            {
                AddDiagnostic
                (
                    graph,
                    FgDiagnostic::Code::READ_BEFORE_WRITE,
                    p.m_Name,
                    texture.m_NameStorage,
                    "'" + p.m_Name + "' reads '" + texture.m_NameStorage + "' before any pass writes it"
                );
            }
        }
        for (const FgTexture s : p.m_Sampled)
        {
            if (Contains(writes, s))
            {
                AddDiagnostic
                (
                    graph,
                    FgDiagnostic::Code::FEEDBACK_LOOP,
                    p.m_Name,
                    graph.m_Textures[s.m_Index].m_NameStorage,
                    "'" + p.m_Name + "' samples '" + graph.m_Textures[s.m_Index].m_NameStorage + "' while writing it"
                );
            }
        }
    }
    if (!graph.m_Diagnostics.empty())
    {
        graph.m_Stats.m_Errors = static_cast<u32>(graph.m_Diagnostics.size());
        return false;
    }

    // 3. render pass groups: adjacent passes with the same attachments become one render pass when the later one keeps what the
    //    earlier drew (loads, no clear) and samples none of the attachments (a sample needs the result resolved first).
    for (u32 i = 0; i < passCount; ++i)
    {
        FgPassRecord& p = graph.m_Passes[i];
        if (p.m_Culled)
        {
            continue;
        }
        if (p.m_Kind == FgPassKind::COPY)
        {
            FgGroup group;
            group.m_Kind = FgPassKind::COPY;
            group.m_Passes.push_back(i);
            group.m_ReadbackSource = p.m_ReadbackSource;
            const FgTextureDesc& d = graph.m_Textures[p.m_ReadbackSource.m_Index].m_Desc;
            group.m_Width = d.m_Width;
            group.m_Height = d.m_Height;
            p.m_Group = static_cast<i32>(graph.m_Groups.size());
            graph.m_Groups.push_back(std::move(group));
            ++graph.m_Stats.m_CopyPasses;
            continue;
        }
        bool merged = false;
        if (!graph.m_Groups.empty() && graph.m_Groups.back().m_Kind == FgPassKind::RENDER)
        {
            FgGroup& last = graph.m_Groups.back();
            const FgPassRecord& first = graph.m_Passes[last.m_Passes.front()];
            bool same =
                first.m_Colors.size() == p.m_Colors.size() && SameTexture(first.m_Depth.m_Texture, p.m_Depth.m_Texture);
            bool keepsContents = FgIsValid(p.m_Depth.m_Texture) ? p.m_Depth.m_Decl.m_LoadPrevious : true;
            for (size_t c = 0; same && c < p.m_Colors.size(); ++c)
            {
                same = SameTexture(first.m_Colors[c].m_Texture, p.m_Colors[c].m_Texture);
                keepsContents &= p.m_Colors[c].m_Decl.m_LoadPrevious;
            }
            bool samplesAttachment = false;
            for (const FgTexture s : p.m_Sampled)
            {
                for (const FgAttachmentUse& c : first.m_Colors)
                {
                    samplesAttachment |= SameTexture(s, c.m_Texture);
                }
                samplesAttachment |= SameTexture(s, first.m_Depth.m_Texture);
            }
            if (same && keepsContents && !samplesAttachment)
            {
                last.m_Passes.push_back(i);
                for (const FgTexture s : p.m_Sampled)
                {
                    if (!Contains(last.m_Sampled, s))
                    {
                        last.m_Sampled.push_back(s);
                    }
                }
                p.m_Group = static_cast<i32>(graph.m_Groups.size() - 1);
                ++graph.m_Stats.m_PassesMerged;
                merged = true;
            }
        }
        if (!merged)
        {
            FgGroup group;
            group.m_Kind = FgPassKind::RENDER;
            group.m_Passes.push_back(i);
            group.m_Sampled = p.m_Sampled;
            for (const FgAttachmentUse& c : p.m_Colors)
            {
                group.m_Colors.push_back({ c.m_Texture, DeriveLoad(c.m_Decl), FgStoreOp::DONT_CARE, c.m_Decl.m_Clear });
            }
            if (FgIsValid(p.m_Depth.m_Texture))
            {
                group.m_HasDepth = true;
                group.m_Depth = { p.m_Depth.m_Texture,
                                  DeriveLoad(p.m_Depth.m_Decl),
                                  FgStoreOp::DONT_CARE,
                                  p.m_Depth.m_Decl.m_Clear };
            }
            const FgTexture sizeSource =
                !group.m_Colors.empty() ? group.m_Colors[0].m_Texture : group.m_Depth.m_Texture;
            if (FgIsValid(sizeSource))
            {
                group.m_Width = graph.m_Textures[sizeSource.m_Index].m_Desc.m_Width;
                group.m_Height = graph.m_Textures[sizeSource.m_Index].m_Desc.m_Height;
            }
            p.m_Group = static_cast<i32>(graph.m_Groups.size());
            graph.m_Groups.push_back(std::move(group));
            ++graph.m_Stats.m_RenderPasses;
        }
    }

    // 4. lifetimes in groups: from the first group that touches a texture to the last
    for (u32 i = 0; i < passCount; ++i)
    {
        const FgPassRecord& p = graph.m_Passes[i];
        if (p.m_Culled)
        {
            continue;
        }
        ReadsOf(p, reads);
        WritesOf(p, writes);
        for (const std::vector<FgTexture>* list : { &reads, &writes })
        {
            for (const FgTexture t : *list)
            {
                FgTextureRecord& texture = graph.m_Textures[t.m_Index];
                texture.m_FirstGroup = texture.m_FirstGroup < 0 ? p.m_Group : std::min(texture.m_FirstGroup, p.m_Group);
                texture.m_LastGroup = std::max(texture.m_LastGroup, p.m_Group);
            }
        }
    }

    // 5. attachment ops: loads came from the declarations; a store is needed when the result is used afterwards or leaves the
    //    graph (an output, or any imported texture: it lives outside), otherwise it stays in tile memory
    for (u32 g = 0; g < graph.m_Groups.size(); ++g)
    {
        FgGroup& group = graph.m_Groups[g];
        if (group.m_Kind != FgPassKind::RENDER)
        {
            continue;
        }
        const auto derive = [&](FgAttachmentPlan& attachment)
        {
            const FgTextureRecord& texture = graph.m_Textures[attachment.m_Texture.m_Index];
            bool usedLater = texture.m_Output || texture.m_Imported;
            for (u32 later = g + 1; later < graph.m_Groups.size() && !usedLater; ++later)
            {
                for (const u32 passIndex : graph.m_Groups[later].m_Passes)
                {
                    ReadsOf(graph.m_Passes[passIndex], reads);
                    usedLater |= Contains(reads, attachment.m_Texture);
                }
            }
            attachment.m_Store = usedLater ? FgStoreOp::STORE : FgStoreOp::DONT_CARE;
            const u64 bytes = FgTextureBytes(texture.m_Desc);
            graph.m_Stats.m_AttachmentBytes +=
                (attachment.m_Load == FgLoadOp::LOAD ? bytes : 0) + (usedLater ? bytes : 0);
        };
        for (FgAttachmentPlan& c : group.m_Colors)
        {
            derive(c);
        }
        if (group.m_HasDepth)
        {
            derive(group.m_Depth);
        }
    }

    // 6. pool slots for transients: sorted by first use, a slot is reusable once its previous user's last group has passed
    //    and the description (format, size) is equal
    for (FgSlot& slot : pool.m_Slots)
    {
        slot.m_BusyUntilGroup = -1;
        slot.m_UsedThisFrame = 0;
    }
    std::vector<u32> transients;
    for (u32 t = 0; t < textureCount; ++t)
    {
        if (!graph.m_Textures[t].m_Imported && graph.m_Textures[t].m_FirstGroup >= 0)
        {
            transients.push_back(t);
        }
    }
    std::stable_sort
    (
        transients.begin(),
        transients.end(),
        [&](u32 a, u32 b)
        {
            return graph.m_Textures[a].m_FirstGroup < graph.m_Textures[b].m_FirstGroup;
        }
    );
    for (const u32 t : transients)
    {
        FgTextureRecord& texture = graph.m_Textures[t];
        graph.m_Stats.m_TransientBytes += FgTextureBytes(texture.m_Desc);
        ++graph.m_Stats.m_TransientTextures;
        i32 chosen = -1;
        for (size_t s = 0; s < pool.m_Slots.size() && chosen < 0; ++s)
        {
            const FgSlot& slot = pool.m_Slots[s];
            if (slot.m_Alive && slot.m_BusyUntilGroup < texture.m_FirstGroup && SameDesc(slot.m_Desc, texture.m_Desc))
            {
                chosen = static_cast<i32>(s);
            }
        }
        for (size_t s = 0; s < pool.m_Slots.size() && chosen < 0; ++s)
        {
            if (!pool.m_Slots[s].m_Alive)  // a released slot: take it over
            {
                chosen = static_cast<i32>(s);
            }
        }
        if (chosen < 0)
        {
            pool.m_Slots.emplace_back();
            chosen = static_cast<i32>(pool.m_Slots.size() - 1);
        }
        FgSlot& slot = pool.m_Slots[static_cast<size_t>(chosen)];
        slot.m_Desc = texture.m_Desc;
        slot.m_Alive = true;
        slot.m_BusyUntilGroup = texture.m_LastGroup;
        ++slot.m_UsedThisFrame;
        texture.m_Slot = chosen;
    }
    for (FgSlot& slot : pool.m_Slots)
    {
        if (slot.m_Alive)
        {
            slot.m_IdleFrames = slot.m_UsedThisFrame > 0 ? 0 : slot.m_IdleFrames + 1;
            if (slot.m_UsedThisFrame > 0)
            {
                ++graph.m_Stats.m_PoolSlotsUsed;
                graph.m_Stats.m_PoolBytesUsed += FgTextureBytes(slot.m_Desc);
            }
        }
    }
    graph.m_Compiled = true;
    return true;
}

std::vector<u32> FgTrimPool(FgPool& pool)
{
    std::vector<u32> released;
    for (u32 s = 0; s < pool.m_Slots.size(); ++s)
    {
        FgSlot& slot = pool.m_Slots[s];
        if (slot.m_Alive && slot.m_IdleFrames > FG_POOL_IDLE_FRAMES)
        {
            slot.m_Alive = false;
            slot.m_Desc = {};
            released.push_back(s);
        }
    }
    return released;
}

// ------------------------------------------------------------------------------------------------ looking at it
FgDebugView FgBuildDebugView(const FrameGraph& graph)
{
    FgDebugView view;
    view.m_Stats = graph.m_Stats;
    view.m_Diagnostics = graph.m_Diagnostics;
    std::vector<FgTexture> list;
    for (const FgPassRecord& p : graph.m_Passes)
    {
        FgDebugPass pass;
        pass.m_Name = p.m_Name;
        pass.m_Culled = p.m_Culled;
        pass.m_Group = p.m_Group;
        if (p.m_Group >= 0 && static_cast<size_t>(p.m_Group) < graph.m_Groups.size())
        {
            pass.m_MergedIntoEarlier = graph.m_Groups[static_cast<size_t>(p.m_Group)].m_Passes.front() !=
                                       static_cast<u32>(&p - graph.m_Passes.data());
        }
        WritesOf(p, list);
        for (const FgTexture t : list)
        {
            if (t.m_Index < graph.m_Textures.size())
            {
                pass.m_Writes.push_back(graph.m_Textures[t.m_Index].m_NameStorage);
            }
        }
        ReadsOf(p, list);
        for (const FgTexture t : list)
        {
            if (t.m_Index < graph.m_Textures.size())
            {
                pass.m_Reads.push_back(graph.m_Textures[t.m_Index].m_NameStorage);
            }
        }
        view.m_Passes.push_back(std::move(pass));
    }
    for (size_t i = 0; i < graph.m_Textures.size(); ++i)
    {
        const FgTextureRecord& t = graph.m_Textures[i];
        FgDebugResource r;
        r.m_Name = t.m_NameStorage;
        r.m_Width = t.m_Desc.m_Width;
        r.m_Height = t.m_Desc.m_Height;
        r.m_Format = t.m_Desc.m_Format;
        r.m_Bytes = FgTextureBytes(t.m_Desc);
        r.m_Imported = t.m_Imported;
        r.m_Output = t.m_Output;
        r.m_FirstGroup = t.m_FirstGroup;
        r.m_LastGroup = t.m_LastGroup;
        r.m_Slot = t.m_Slot;
        if (t.m_Slot >= 0)
        {
            for (size_t j = 0; j < graph.m_Textures.size(); ++j)
            {
                if (j != i && graph.m_Textures[j].m_Slot == t.m_Slot)
                {
                    r.m_SharesSlotWith.push_back(graph.m_Textures[j].m_NameStorage);
                }
            }
        }
        view.m_Resources.push_back(std::move(r));
    }
    for (const FgGroup& g : graph.m_Groups)
    {
        FgDebugGroup group;
        group.m_Kind = g.m_Kind;
        for (const u32 p : g.m_Passes)
        {
            group.m_Passes.push_back(graph.m_Passes[p].m_Name);
        }
        const auto add = [&](const FgAttachmentPlan& a)
        {
            const FgTextureRecord& t = graph.m_Textures[a.m_Texture.m_Index];
            const u64 bytes = FgTextureBytes(t.m_Desc);
            group.m_Attachments.push_back({ t.m_NameStorage,
                                            a.m_Load,
                                            a.m_Store,
                                            (a.m_Load == FgLoadOp::LOAD ? bytes : 0) +
                                                (a.m_Store == FgStoreOp::STORE ? bytes : 0) });
        };
        for (const FgAttachmentPlan& c : g.m_Colors)
        {
            add(c);
        }
        if (g.m_HasDepth)
        {
            add(g.m_Depth);
        }
        view.m_Groups.push_back(std::move(group));
    }
    return view;
}

std::string FgDescribe(const FrameGraph& graph)
{
    const FgDebugView view = FgBuildDebugView(graph);
    std::string out;
    char line[320];
    for (const FgDebugPass& p : view.m_Passes)
    {
        std::snprintf
        (
            line,
            sizeof line,
            "pass %-14s %s%s",
            p.m_Name.c_str(),
            p.m_Culled ? "CULLED" : "run   ",
            p.m_MergedIntoEarlier ? " (merged)" : ""
        );
        out += line;
        if (!p.m_Culled && p.m_Group >= 0)
        {
            const bool copy = view.m_Groups[static_cast<size_t>(p.m_Group)].m_Kind == FgPassKind::COPY;
            std::snprintf(line, sizeof line, " %s %d", copy ? "copy" : "render pass", p.m_Group);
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
    for (size_t g = 0; g < view.m_Groups.size(); ++g)
    {
        const FgDebugGroup& group = view.m_Groups[g];
        std::snprintf(line, sizeof line, "%s %zu:", group.m_Kind == FgPassKind::RENDER ? "render pass" : "copy", g);
        out += line;
        for (const FgDebugGroup::Attachment& a : group.m_Attachments)
        {
            std::snprintf
            (
                line,
                sizeof line,
                " [%s load %s store %s %llu B]",
                a.m_Texture.c_str(),
                FgLoadOpName(a.m_Load),
                FgStoreOpName(a.m_Store),
                static_cast<unsigned long long>(a.m_Bytes)
            );
            out += line;
        }
        out += "\n";
    }
    for (const FgDebugResource& r : view.m_Resources)
    {
        std::snprintf
        (
            line,
            sizeof line,
            "texture %-12s %ux%u %-7s %s groups [%d..%d] slot %d",
            r.m_Name.c_str(),
            r.m_Width,
            r.m_Height,
            FgFormatName(r.m_Format),
            r.m_Imported ? "imported " : "transient",
            r.m_FirstGroup,
            r.m_LastGroup,
            r.m_Slot
        );
        out += line;
        for (const std::string& other : r.m_SharesSlotWith)
        {
            out += " shares with " + other;
        }
        out += "\n";
    }
    const FgStats& s = view.m_Stats;
    std::snprintf
    (
        line,
        sizeof line,
        "%u passes (%u culled, %u merged) -> %u render passes + %u copies, attachment traffic %llu B, transient %llu B "
        "-> pool %llu B in %u slots, %u errors\n",
        s.m_PassesDeclared,
        s.m_PassesCulled,
        s.m_PassesMerged,
        s.m_RenderPasses,
        s.m_CopyPasses,
        static_cast<unsigned long long>(s.m_AttachmentBytes),
        static_cast<unsigned long long>(s.m_TransientBytes),
        static_cast<unsigned long long>(s.m_PoolBytesUsed),
        s.m_PoolSlotsUsed,
        s.m_Errors
    );
    out += line;
    for (const FgDiagnostic& d : view.m_Diagnostics)
    {
        out += "ERROR: " + d.m_Message + "\n";
    }
    return out;
}
}  // namespace render
