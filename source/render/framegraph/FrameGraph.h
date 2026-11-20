// source/render/framegraph/FrameGraph.h
// A typed frame graph in the textbook declare / compile / execute design (declaration order is the timeline), made generic and given what tile GPUs need:
//   * typed texture handles, formats and sizes (no CPU buffers);
//   * passes declare what they touch: colour / depth attachments (with a clear value or "load what is there"), sampled reads,
//     a readback; transient textures are created by the pass that writes them first;
//   * compile culls passes that do not contribute to an output, validates read-before-write, merges adjacent passes that use
//     the same attachments into one render pass, derives each attachment's load / store op (a transient that nobody reads
//     later is never stored: on a tile GPU it never leaves tile memory), and assigns transient textures to pool slots by
//     lifetime (equal format and size, disjoint lifetimes share one slot: pool reuse; true memory aliasing is not implemented);
//   * compute and transfer passes: buffers are graph resources (imported, with a size), a compute pass reads and writes buffers and
//     storage textures and samples textures; the plan derives the barriers between passes (read after write, write after
//     read, write after write) and refuses a read of something nobody wrote;
//   * the result is plain data (FgPlan, FrameGraphDebugView) that the executor (FrameGraphExecutor.h) and the editor read.
// This file has no GPU dependency: the planning is tested host-free (tests/FrameGraphTests.cpp).
//
// USAGE (once per frame; the graph is rebuilt from declarations, the pool persists):
//   render::FrameGraph graph;  render::FrameGraphPool pool;                            // pool outlives frames
//   render::ResetFrameGraph(graph);
//   const render::FrameGraphTexture target = render::ImportTexture(graph, { .m_DebugName = "Preview", .m_Width = 256, .m_Height = 256 }, ...);
//   render::MarkOutput(graph, target);
//   render::AddPass(graph, "Forward",
//       [&](render::FrameGraphPassBuilder& b)
//       {
//           render::WriteColorAttachment(b, target, { .m_HasClear = true });
//           const render::FrameGraphTexture depth = render::CreateTransientTexture(b, { .m_DebugName = "Depth", .m_Width = 256, .m_Height = 256, .m_Format = render::FrameGraphTextureFormat::D32F });
//           render::WriteDepthAttachment(b, depth, { .m_HasClear = true, .m_ClearValue = { { 1.0f } } });
//       },
//       [&](const render::FrameGraphPassContext& c) { /* record draws */ });
//   render::CompileFrameGraph(graph, pool);                       // cull, validate, merge, ops, lifetimes, slots
//   render::DescribeFrameGraph(graph)                              // text of the plan; BuildDebugView(graph) for a UI
// A pass with CPU work to do before recording (a cull, a draw stream) passes a prepare callback between setup and execute:
//   render::AddPass(graph, "Forward", setup, [&] { /* build the draw stream */ }, [&](const render::FrameGraphPassContext& c) { ... });
// After compile, RunFrameGraphPrepares runs the prepare of every surviving pass as one job each (the executor calls it before
// it records). A culled pass costs nothing: its prepare is never submitted. Prepares of one frame may overlap, so a prepare
// reads only what its pass declared or what no prepare writes, writes only what its own execute reads, and makes no GPU call.
#pragma once

#include <functional>
#include <string>
#include <vector>

#include <core/Allocator.h>
#include <core/BasicTypes.h>
#include <reflect/MetaTags.h>

namespace render
{
constexpr u32 FRAME_GRAPH_INVALID_INDEX = 0xffffffffu;
constexpr u32 FRAME_GRAPH_MAX_COLOR_ATTACHMENTS = 4;
constexpr u32 FRAME_GRAPH_POOL_IDLE_FRAMES = 8;  // an unused pool slot is released after this many frames (TrimPool)

// ------------------------------------------------------------------------------------------------ resources
enum class FrameGraphTextureFormat : u8
{
    RGBA8,
    RGBA16F,
    RGBA32F,
    D32F,
    R32F,  // one float channel: the Hi-Z depth pyramid levels (written by compute as a storage texture, sampled later)
};

u32 BytesPerPixel(FrameGraphTextureFormat format);
bool IsDepthFormat(FrameGraphTextureFormat format);
const char* TextureFormatName(FrameGraphTextureFormat format);

struct FrameGraphTextureDesc
{
    const char* m_DebugName = "";
    u32 m_Width = 0;
    u32 m_Height = 0;
    FrameGraphTextureFormat m_Format = FrameGraphTextureFormat::RGBA8;
};

inline u64 TextureBytes(const FrameGraphTextureDesc& desc)
{
    return static_cast<u64>(desc.m_Width) * desc.m_Height * BytesPerPixel(desc.m_Format);
}

// Typed handle: an index into the graph's buffer table for this frame. Buffers are imported only (the cull state, the instance
// table, the visibility history): their GPU objects outlive the frame and the callbacks bind them themselves.
struct FrameGraphBuffer
{
    u32 m_Index = FRAME_GRAPH_INVALID_INDEX;
};

inline bool IsValid(FrameGraphBuffer buffer)
{
    return buffer.m_Index != FRAME_GRAPH_INVALID_INDEX;
}

struct FrameGraphBufferDesc
{
    const char* m_DebugName = "";
    u64 m_Size = 0;
};

// Typed handle: an index into the graph's texture table for this frame.
struct FrameGraphTexture
{
    u32 m_Index = FRAME_GRAPH_INVALID_INDEX;
};

inline bool IsValid(FrameGraphTexture texture)
{
    return texture.m_Index != FRAME_GRAPH_INVALID_INDEX;
}

enum class FrameGraphLoadOp : u8
{
    LOAD,  // keep the contents the texture already has (read from memory into tile memory)
    CLEAR,
    DONT_CARE,  // the pass overwrites everything: nothing to load
};

enum class FrameGraphStoreOp : u8
{
    STORE,  // someone reads the result later, or it is an output
    DONT_CARE,  // nobody does: the contents never leave tile memory
};

enum class FrameGraphPassType : u8
{
    RENDER,
    COPY,  // a readback of a texture to the CPU
    COMPUTE,  // compute dispatches: the callback records its own compute passes (BeginComputePass; it gets no render pass)
    TRANSFER,  // buffer / texture uploads: the callback runs the copies (FlushUploads), it gets no render pass
};

struct FrameGraphClearValue
{
    f32 m_Value[4] = {};
};

// What a pass says about an attachment it writes.
struct FrameGraphAttachmentDesc
{
    bool m_KeepsContents = false;  // blends with / draws over what is there: the contents must be loaded
    bool m_HasClear = false;  // otherwise, when not loading, the pass overwrites every pixel (DONT_CARE)
    FrameGraphClearValue m_ClearValue = {};
};

// ------------------------------------------------------------------------------------------------ the graph
struct FrameGraphPassContext;
struct RenderContext;  // RenderSystems.h: the application's job system, passed down
using FrameGraphExecuteCallback = std::function<void(const FrameGraphPassContext&)>;
using FrameGraphPrepareCallback = std::function<void()>;

struct FrameGraphTextureRecord
{
    FrameGraphTextureDesc m_Desc;
    bool m_IsImported = false;
    bool m_HasContent = false;  // imported only: holds valid pixels before the frame (a persistent target we load from)
    u64 m_ExternalHandle = 0;  // imported only: the executor's handle for the external texture
    std::string m_NameStorage;  // m_Desc.m_Name points here
    // Filled by compile.
    bool m_IsOutput = false;
    i32 m_FirstCompiledPass = -1;  // lifetime in render-pass groups, -1 = unused this frame
    i32 m_LastCompiledPass = -1;
    i32 m_PoolSlot = -1;  // pool slot of a transient
};

struct FrameGraphBufferRecord
{
    FrameGraphBufferDesc m_Desc;
    std::string m_NameStorage;  // m_Desc.m_DebugName points here
    bool m_HasContent = false;  // holds valid data before the frame (a persistent table, last frame's history)
    u64 m_ExternalHandle = 0;  // the caller's handle for the GPU buffer
    // Filled by compile.
    i32 m_FirstCompiledPass = -1;
    i32 m_LastCompiledPass = -1;
};

struct FrameGraphAttachment
{
    FrameGraphTexture m_Texture;
    FrameGraphAttachmentDesc m_Desc;
};

struct FrameGraphPassRecord
{
    std::string m_Name;
    FrameGraphPassType m_Type = FrameGraphPassType::RENDER;
    std::vector<FrameGraphAttachment> m_ColorAttachments;
    FrameGraphAttachment m_DepthAttachment;  // m_Texture invalid = none
    std::vector<FrameGraphTexture> m_SampledTextures;
    FrameGraphTexture m_ReadbackSource;
    std::vector<FrameGraphTexture> m_CreatedTextures;
    std::vector<FrameGraphBuffer> m_ReadBuffers;  // storage / indirect / vertex reads
    std::vector<FrameGraphBuffer> m_WriteBuffers;  // storage writes, upload targets
    std::vector<FrameGraphTexture> m_StorageReadTextures;
    std::vector<FrameGraphTexture> m_StorageWriteTextures;
    bool m_HasSideEffect = false;
    FrameGraphPrepareCallback m_Prepare;  // empty = the pass has no CPU work before recording
    FrameGraphExecuteCallback m_Execute;
    // Filled by compile.
    bool m_IsCulled = true;
    i32 m_CompiledPass = -1;  // the render pass (or copy) this pass ended up in
};

struct FrameGraphDiagnostic
{
    enum class Code : u8
    {
        READ_BEFORE_WRITE,  // a pass reads a texture no earlier pass writes (and it has no content to start with)
        FEEDBACK_LOOP,  // a pass samples a texture it also writes
        INVALID_TEXTURE_HANDLE,  // a handle that does not belong to this frame's graph
        INVALID_BUFFER_HANDLE,  // the same for a buffer
        OUT_OF_MEMORY,  // the frame allocator passed to CompileFrameGraph ran out
    };
    Code m_Code = Code::READ_BEFORE_WRITE;
    std::string m_PassName;
    std::string m_TextureName;
    std::string m_Message;
};

// One attachment of a compiled render pass.
struct FrameGraphAttachmentPlan
{
    FrameGraphTexture m_Texture;
    FrameGraphLoadOp m_LoadOp = FrameGraphLoadOp::DONT_CARE;
    FrameGraphStoreOp m_StoreOp = FrameGraphStoreOp::DONT_CARE;
    FrameGraphClearValue m_ClearValue = {};
};

// A compiled render pass (or copy): one or more declared passes merged.
struct FrameGraphCompiledPass
{
    FrameGraphPassType m_Type = FrameGraphPassType::RENDER;
    std::vector<u32> m_DeclaredPasses;  // declared pass indices, in order
    std::vector<FrameGraphAttachmentPlan> m_ColorAttachments;
    bool m_HasDepth = false;
    FrameGraphAttachmentPlan m_DepthAttachment;
    std::vector<FrameGraphTexture> m_SampledTextures;
    FrameGraphTexture m_ReadbackSource;
    u32 m_Width = 0;
    u32 m_Height = 0;
};

// What the order of two passes owes a resource: the later pass must see the earlier one's work (a read after a write), must not
// overwrite what the earlier one still reads (write after read) or must land after the earlier write (write after write).
// SDL GPU inserts the native transitions itself and native Vulkan places a barrier at every pass boundary; this list is the plan's own record of them (for validation, the debug view
// and a backend that does insert barriers).
enum class FrameGraphHazard : u8
{
    READ_AFTER_WRITE,
    WRITE_AFTER_READ,
    WRITE_AFTER_WRITE,
};

struct FrameGraphBarrier
{
    bool m_IsBuffer = false;  // otherwise a texture
    u32 m_Resource = 0;  // buffer or texture index
    u32 m_FromCompiledPass = 0;
    u32 m_ToCompiledPass = 0;
    FrameGraphHazard m_Hazard = FrameGraphHazard::READ_AFTER_WRITE;
};

META_STRUCT(inspect, stats)
struct FrameGraphStats
{
    u32 m_DeclaredPassCount = 0;
    u32 m_CulledPassCount = 0;
    META_PROPERTY(plot)
    u32 m_RenderPassCount = 0;  // after merging
    u32 m_CopyPassCount = 0;
    u32 m_ComputePassCount = 0;
    u32 m_TransferPassCount = 0;
    u32 m_BufferCount = 0;
    u32 m_BarrierCount = 0;
    u32 m_MergedPassCount = 0;  // declared passes that joined an earlier render pass
    u64 m_AttachmentBytes = 0;  // bytes loaded from + stored to memory by attachments (tile memory traffic not counted)
    u32 m_TransientTextureCount = 0;
    u64 m_TransientBytes = 0;  // as declared, before pool reuse
    u32 m_UsedPoolSlotCount = 0;
    u64 m_PoolBytesUsed = 0;  // what the used slots hold, after reuse
    u32 m_ErrorCount = 0;
};

// The pool of transient textures that persists across frames. A slot is a texture description plus a "busy until" marker that
// compile resets every frame; the executor keeps the GPU texture of slot i at the same index.
struct FrameGraphPoolSlot
{
    FrameGraphTextureDesc m_Desc;
    bool m_IsAlive = false;
    i32 m_BusyUntilCompiledPass = -1;  // within the frame being compiled
    u32 m_IdleFrames = 0;  // frames since the slot was last used
    u32 m_UseCountThisFrame = 0;
};

struct FrameGraphPool
{
    std::vector<FrameGraphPoolSlot> m_Slots;
};

struct FrameGraph
{
    std::vector<FrameGraphTextureRecord> m_Textures;
    std::vector<FrameGraphBufferRecord> m_Buffers;
    std::vector<FrameGraphPassRecord> m_Passes;
    std::vector<FrameGraphBarrier> m_Barriers;
    std::vector<FrameGraphTexture> m_Outputs;
    std::vector<FrameGraphCompiledPass> m_CompiledPasses;
    std::vector<FrameGraphDiagnostic> m_Diagnostics;
    FrameGraphStats m_Stats;
    bool m_IsCompiled = false;
};

// Builder handed to a pass's setup callback: the only way a pass declares what it touches.
struct FrameGraphPassBuilder
{
    FrameGraph* m_Graph = nullptr;
    u32 m_PassIndex = 0;
};

// What the executor hands to a pass's execute callback.
struct FrameGraphGpuPool;

struct FrameGraphPassContext
{
    const FrameGraph* m_Graph = nullptr;
    u32 m_PassIndex = 0;
    // Resolves transient textures: ResolveGraphTexture (FrameGraphExecutor.h). Passes record through the Device command API
    // (the executor has begun the render pass of a render pass; compute and transfer passes begin their own work).
    const FrameGraphGpuPool* m_GpuPool = nullptr;
};

// ------------------------------------------------------------------------------------------------ declaring
void ResetFrameGraph(FrameGraph& graph);
// An external texture (a persistent target, the back buffer). `userData` is returned to the executor to find it.
FrameGraphTexture ImportTexture
(
    FrameGraph& graph,
    const FrameGraphTextureDesc& desc,
    bool hasContent,
    u64 externalHandle
);
// An external buffer (a persistent table). `hasContent`: valid data before the frame, so a first read is not an error. A pass that
// writes an imported buffer is never culled (the data outlives the frame).
FrameGraphBuffer ImportBuffer(FrameGraph& graph, const FrameGraphBufferDesc& desc, bool hasContent, u64 externalHandle);
void MarkOutput(FrameGraph& graph, FrameGraphTexture texture);
// Runs `setup` now (declarations are visible to later passes at once) and stores `execute` for later.
void AddPass
(
    FrameGraph& graph,
    const char* name,
    const std::function<void(FrameGraphPassBuilder&)>& setup,
    FrameGraphExecuteCallback execute
);
// The same with CPU work to run before recording; `prepare` may be empty.
void AddPass
(
    FrameGraph& graph,
    const char* name,
    const std::function<void(FrameGraphPassBuilder&)>& setup,
    FrameGraphPrepareCallback prepare,
    FrameGraphExecuteCallback execute
);

// Inside setup:
FrameGraphTexture CreateTransientTexture
(
    FrameGraphPassBuilder& builder,
    const FrameGraphTextureDesc& desc
);  // transient; the creating pass must write it first
void WriteColorAttachment
(
    FrameGraphPassBuilder& builder,
    FrameGraphTexture texture,
    const FrameGraphAttachmentDesc& desc
);
void WriteDepthAttachment
(
    FrameGraphPassBuilder& builder,
    FrameGraphTexture texture,
    const FrameGraphAttachmentDesc& desc
);
void SampleTexture(FrameGraphPassBuilder& builder, FrameGraphTexture texture);  // read as a texture in a shader
void ReadbackTexture
(
    FrameGraphPassBuilder& builder,
    FrameGraphTexture texture
);  // copy to the CPU; makes the pass a copy pass
void MarkSideEffect(FrameGraphPassBuilder& builder);  // never culled
// Pass kinds without attachments. Declare what the pass touches with the calls below, then record the work in the callback.
void SetPassType(FrameGraphPassBuilder& builder, FrameGraphPassType kind);  // COMPUTE or TRANSFER
void ReadBuffer
(
    FrameGraphPassBuilder& builder,
    FrameGraphBuffer buffer
);  // storage read, indirect arguments, vertex data
void WriteBuffer(FrameGraphPassBuilder& builder, FrameGraphBuffer buffer);  // storage write, upload destination
void ReadStorageTexture(FrameGraphPassBuilder& builder, FrameGraphTexture texture);
void WriteStorageTexture
(
    FrameGraphPassBuilder& builder,
    FrameGraphTexture texture
);  // a transient is created by the pass that writes it first

// ------------------------------------------------------------------------------------------------ compiling
// Cull, validate, merge, derive ops, lifetimes, pool slots. Errors are collected in m_Diagnostics (and m_Stats.m_Errors);
// a graph with errors must not be executed. Temporaries come from `frame` (core::GetFrameAllocator: the per-frame arena,
// or the heap in AllocatorMode::GLOBAL); the overload without it uses the heap.
bool CompileFrameGraph(FrameGraph& graph, FrameGraphPool& pool, core::Allocator frame);
inline bool CompileFrameGraph(FrameGraph& graph, FrameGraphPool& pool)
{
    return CompileFrameGraph(graph, pool, core::HeapAllocator());
}
// Releases slots idle for FRAME_GRAPH_POOL_IDLE_FRAMES frames and returns the indices released (the executor frees their textures).
std::vector<u32> TrimPool(FrameGraphPool& pool);

// Submits the prepare of every pass that survived compile as one job on context.m_Jobs, waits for them (the calling thread helps)
// and returns how many ran. Culled passes are skipped. Without a job system the prepares run here, in plan order, with the same
// result. Does nothing on a graph that is not compiled or has errors. ExecuteFrameGraph calls this before it records.
u32 RunFrameGraphPrepares(const FrameGraph& graph, const RenderContext& context);

// Memory aliasing of pool slots (the executor uses it on native Vulkan with the aliasing tier): every slot used this frame
// gets an offset in one memory block; two slots whose lifetimes (compiled-pass ranges) overlap never share bytes, two whose
// lifetimes are disjoint may. Greedy placement, largest first, each at the lowest aligned offset that fits.
struct FrameGraphAliasingPlan
{
    std::vector<u64> m_Offsets;  // per pool slot
    std::vector<u8> m_IsPlaced;  // per pool slot: 0 = not in the block (unused this frame, or 0 bytes given)
    u64 m_TotalBytes = 0;  // size of the block
    u64 m_UnaliasedBytes = 0;  // the sum of the placed slots (what separate allocations would take)
};
// `slotBytes` and `slotAlignments` per pool slot (from the device's memory requirements); 0 bytes keeps a slot out.
FrameGraphAliasingPlan PlanAliasing
(
    const FrameGraph& graph,
    const std::vector<u64>& slotBytes,
    const std::vector<u64>& slotAlignments
);

// ------------------------------------------------------------------------------------------------ looking at it
// Plain data for a UI: passes, resources and lifetimes. The editor draws it later; nothing here depends on ImGui.
struct FrameGraphDebugPass
{
    std::string m_Name;
    FrameGraphPassType m_Type = FrameGraphPassType::RENDER;
    bool m_IsCulled = false;
    i32 m_CompiledPass = -1;
    bool m_IsMergedIntoEarlier = false;
    std::vector<std::string> m_Writes;  // textures and buffers, attachments and storage
    std::vector<std::string> m_Reads;
};

struct FrameGraphDebugBuffer
{
    std::string m_Name;
    u64 m_Size = 0;
    bool m_HasContent = false;
    i32 m_FirstCompiledPass = -1;  // -1 = unused (all its users were culled)
    i32 m_LastCompiledPass = -1;
};

struct FrameGraphDebugBarrier
{
    std::string m_ResourceName;
    bool m_IsBuffer = false;
    u32 m_FromCompiledPass = 0;
    u32 m_ToCompiledPass = 0;
    FrameGraphHazard m_Hazard = FrameGraphHazard::READ_AFTER_WRITE;
};

struct FrameGraphDebugTexture
{
    std::string m_Name;
    u32 m_Width = 0;
    u32 m_Height = 0;
    FrameGraphTextureFormat m_Format = FrameGraphTextureFormat::RGBA8;
    u64 m_Bytes = 0;
    bool m_IsImported = false;
    bool m_IsOutput = false;
    i32 m_FirstCompiledPass = -1;  // lifetime in compiled render passes, -1 = unused (all its users were culled)
    i32 m_LastCompiledPass = -1;
    i32 m_PoolSlot = -1;
    std::vector<std::string> m_SharesSlotWith;  // other transients of this frame in the same slot
};

struct FrameGraphDebugCompiledPass
{
    FrameGraphPassType m_Type = FrameGraphPassType::RENDER;
    std::vector<std::string> m_PassNames;
    struct Attachment
    {
        std::string m_TextureName;
        FrameGraphLoadOp m_LoadOp = FrameGraphLoadOp::DONT_CARE;
        FrameGraphStoreOp m_StoreOp = FrameGraphStoreOp::DONT_CARE;
        u64 m_Bytes = 0;  // memory traffic of this attachment (loaded plus stored)
    };
    std::vector<Attachment> m_Attachments;
};

struct FrameGraphDebugView
{
    std::vector<FrameGraphDebugPass> m_Passes;
    std::vector<FrameGraphDebugTexture> m_Textures;
    std::vector<FrameGraphDebugBuffer> m_Buffers;
    std::vector<FrameGraphDebugBarrier> m_Barriers;
    std::vector<FrameGraphDebugCompiledPass> m_CompiledPasses;
    std::vector<FrameGraphDiagnostic> m_Diagnostics;
    FrameGraphStats m_Stats;
};

FrameGraphDebugView BuildDebugView(const FrameGraph& graph);
// The same as readable text (logs, tests, a first editor panel).
std::string DescribeFrameGraph(const FrameGraph& graph);
const char* LoadOpName(FrameGraphLoadOp op);
const char* StoreOpName(FrameGraphStoreOp op);
const char* PassTypeName(FrameGraphPassType kind);
const char* HazardName(FrameGraphHazard hazard);
}  // namespace render
