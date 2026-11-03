// source/render/framegraph/framegraph.h
// A typed frame graph, the textbook design (declare, compile, execute;
// declaration order is the timeline) made generic and given what tile GPUs need:
//   * typed texture handles, formats and sizes (no CPU buffers);
//   * passes declare what they touch: colour / depth attachments (with a clear value or "load what is there"), sampled reads,
//     a readback; transient textures are created by the pass that writes them first;
//   * compile culls passes that do not contribute to an output, validates read-before-write, merges adjacent passes that use
//     the same attachments into one render pass, derives each attachment's load / store op (a transient that nobody reads
//     later is never stored: on a tile GPU it never leaves tile memory), and assigns transient textures to pool slots by
//     lifetime (equal format and size, disjoint lifetimes share one slot: pool reuse; true memory aliasing is not implemented);
//   * the result is plain data (FgPlan, FgDebugView) that the executor (framegraph_gpu.h) and the editor read.
// This file has no GPU dependency: the planning is tested host-free (tests/framegraph_tests.cpp).
//
// USAGE (once per frame; the graph is rebuilt from declarations, the pool persists):
//   render::FrameGraph graph;  render::FgPool pool;                            // pool outlives frames
//   render::FgReset(graph);
//   const render::FgTexture target = render::FgImport(graph, { .m_Name = "Preview", .m_Width = 256, .m_Height = 256 }, ...);
//   render::FgMarkOutput(graph, target);
//   render::FgAddPass(graph, "Forward",
//       [&](render::FgPassBuilder& b)
//       {
//           render::FgWriteColor(b, target, { .m_HasClear = true });
//           const render::FgTexture depth = render::FgCreate(b, { .m_Name = "Depth", .m_Width = 256, .m_Height = 256, .m_Format = render::FgFormat::D32F });
//           render::FgWriteDepth(b, depth, { .m_HasClear = true, .m_Clear = { 1.0f } });
//       },
//       [&](const render::FgPassContext& c) { /* record draws */ });
//   render::FgCompile(graph, pool);                       // cull, validate, merge, ops, lifetimes, slots
//   render::FgDescribe(graph)                              // text of the plan; FgBuildDebugView(graph) for a UI
#pragma once

#include <functional>
#include <string>
#include <vector>

#include <core/BasicTypes.h>

namespace render
{
constexpr u32 FG_INVALID = 0xffffffffu;
constexpr u32 FG_MAX_COLOR_ATTACHMENTS = 4;
constexpr u32 FG_POOL_IDLE_FRAMES = 8;  // an unused pool slot is released after this many frames (FgTrimPool)

// ------------------------------------------------------------------------------------------------ resources
enum class FgFormat : u8
{
    RGBA8,
    RGBA16F,
    RGBA32F,
    D32F,
};

u32 FgBytesPerPixel(FgFormat format);
bool FgIsDepth(FgFormat format);
const char* FgFormatName(FgFormat format);

struct FgTextureDesc
{
    const char* m_Name = "";
    u32 m_Width = 0;
    u32 m_Height = 0;
    FgFormat m_Format = FgFormat::RGBA8;
};

inline u64 FgTextureBytes(const FgTextureDesc& desc)
{
    return static_cast<u64>(desc.m_Width) * desc.m_Height * FgBytesPerPixel(desc.m_Format);
}

// Typed handle: an index into the graph's texture table for this frame.
struct FgTexture
{
    u32 m_Index = FG_INVALID;
};

inline bool FgIsValid(FgTexture texture)
{
    return texture.m_Index != FG_INVALID;
}

enum class FgLoadOp : u8
{
    LOAD,  // keep the contents the texture already has (read from memory into tile memory)
    CLEAR,
    DONT_CARE,  // the pass overwrites everything: nothing to load
};

enum class FgStoreOp : u8
{
    STORE,  // someone reads the result later, or it is an output
    DONT_CARE,  // nobody does: the contents never leave tile memory
};

enum class FgPassKind : u8
{
    RENDER,
    COPY,  // a readback of a texture to the CPU
};

struct FgClear
{
    f32 m_Value[4] = {};
};

// What a pass says about an attachment it writes.
struct FgAttachmentDecl
{
    bool m_LoadPrevious = false;  // blends with / draws over what is there: the contents must be loaded
    bool m_HasClear = false;  // otherwise, when not loading, the pass overwrites every pixel (DONT_CARE)
    FgClear m_Clear = {};
};

// ------------------------------------------------------------------------------------------------ the graph
struct FgPassContext;
using FgExecuteFn = std::function<void(const FgPassContext&)>;

struct FgTextureRecord
{
    FgTextureDesc m_Desc;
    bool m_Imported = false;
    bool m_HasContent = false;  // imported only: holds valid pixels before the frame (a persistent target we load from)
    u64 m_UserData = 0;  // imported only: the executor's handle for the external texture
    std::string m_NameStorage;  // m_Desc.m_Name points here
    // Filled by compile.
    bool m_Output = false;
    i32 m_FirstGroup = -1;  // lifetime in render-pass groups, -1 = unused this frame
    i32 m_LastGroup = -1;
    i32 m_Slot = -1;  // pool slot of a transient
};

struct FgAttachmentUse
{
    FgTexture m_Texture;
    FgAttachmentDecl m_Decl;
};

struct FgPassRecord
{
    std::string m_Name;
    FgPassKind m_Kind = FgPassKind::RENDER;
    std::vector<FgAttachmentUse> m_Colors;
    FgAttachmentUse m_Depth;  // m_Texture invalid = none
    std::vector<FgTexture> m_Sampled;
    FgTexture m_ReadbackSource;
    std::vector<FgTexture> m_Created;
    bool m_SideEffect = false;
    FgExecuteFn m_Execute;
    // Filled by compile.
    bool m_Culled = true;
    i32 m_Group = -1;  // the render pass (or copy) this pass ended up in
};

struct FgDiagnostic
{
    enum class Code : u8
    {
        READ_BEFORE_WRITE,  // a pass reads a texture no earlier pass writes (and it has no content to start with)
        FEEDBACK_LOOP,  // a pass samples a texture it also writes
        BAD_TEXTURE,  // a handle that does not belong to this frame's graph
    };
    Code m_Code = Code::READ_BEFORE_WRITE;
    std::string m_Pass;
    std::string m_Texture;
    std::string m_Message;
};

// One attachment of a compiled render pass.
struct FgAttachmentPlan
{
    FgTexture m_Texture;
    FgLoadOp m_Load = FgLoadOp::DONT_CARE;
    FgStoreOp m_Store = FgStoreOp::DONT_CARE;
    FgClear m_Clear = {};
};

// A compiled render pass (or copy): one or more declared passes merged.
struct FgGroup
{
    FgPassKind m_Kind = FgPassKind::RENDER;
    std::vector<u32> m_Passes;  // declared pass indices, in order
    std::vector<FgAttachmentPlan> m_Colors;
    bool m_HasDepth = false;
    FgAttachmentPlan m_Depth;
    std::vector<FgTexture> m_Sampled;
    FgTexture m_ReadbackSource;
    u32 m_Width = 0;
    u32 m_Height = 0;
};

struct FgStats
{
    u32 m_PassesDeclared = 0;
    u32 m_PassesCulled = 0;
    u32 m_RenderPasses = 0;  // after merging
    u32 m_CopyPasses = 0;
    u32 m_PassesMerged = 0;  // declared passes that joined an earlier render pass
    u64 m_AttachmentBytes = 0;  // bytes loaded from + stored to memory by attachments (tile memory traffic not counted)
    u32 m_TransientTextures = 0;
    u64 m_TransientBytes = 0;  // as declared, before pool reuse
    u32 m_PoolSlotsUsed = 0;
    u64 m_PoolBytesUsed = 0;  // what the used slots hold, after reuse
    u32 m_Errors = 0;
};

// The pool of transient textures that persists across frames. A slot is a texture description plus a "busy until" marker that
// compile resets every frame; the executor keeps the GPU texture of slot i at the same index.
struct FgSlot
{
    FgTextureDesc m_Desc;
    bool m_Alive = false;
    i32 m_BusyUntilGroup = -1;  // within the frame being compiled
    u32 m_IdleFrames = 0;  // frames since the slot was last used
    u32 m_UsedThisFrame = 0;
};

struct FgPool
{
    std::vector<FgSlot> m_Slots;
};

struct FrameGraph
{
    std::vector<FgTextureRecord> m_Textures;
    std::vector<FgPassRecord> m_Passes;
    std::vector<FgTexture> m_Outputs;
    std::vector<FgGroup> m_Groups;
    std::vector<FgDiagnostic> m_Diagnostics;
    FgStats m_Stats;
    bool m_Compiled = false;
};

// Builder handed to a pass's setup callback: the only way a pass declares what it touches.
struct FgPassBuilder
{
    FrameGraph* m_Graph = nullptr;
    u32 m_Pass = 0;
};

// What the executor hands to a pass's execute callback.
struct FgPassContext
{
    const FrameGraph* m_Graph = nullptr;
    u32 m_Pass = 0;
    void* m_Native = nullptr;  // the executor's render pass object (SDL_GPURenderPass* for the GPU executor)
};

// ------------------------------------------------------------------------------------------------ declaring
void FgReset(FrameGraph& graph);
// An external texture (a persistent target, the back buffer). `userData` is returned to the executor to find it.
FgTexture FgImport(FrameGraph& graph, const FgTextureDesc& desc, bool hasContent, u64 userData);
void FgMarkOutput(FrameGraph& graph, FgTexture texture);
// Runs `setup` now (declarations are visible to later passes at once) and stores `execute` for later.
void FgAddPass
(
    FrameGraph& graph,
    const char* name,
    const std::function<void(FgPassBuilder&)>& setup,
    FgExecuteFn execute
);

// Inside setup:
FgTexture FgCreate
(
    FgPassBuilder& builder,
    const FgTextureDesc& desc
);  // transient; the creating pass must write it first
void FgWriteColor(FgPassBuilder& builder, FgTexture texture, const FgAttachmentDecl& decl);
void FgWriteDepth(FgPassBuilder& builder, FgTexture texture, const FgAttachmentDecl& decl);
void FgSample(FgPassBuilder& builder, FgTexture texture);  // read as a texture in a shader
void FgReadback(FgPassBuilder& builder, FgTexture texture);  // copy to the CPU; makes the pass a copy pass
void FgSideEffect(FgPassBuilder& builder);  // never culled

// ------------------------------------------------------------------------------------------------ compiling
// Cull, validate, merge, derive ops, lifetimes, pool slots. Errors are collected in m_Diagnostics (and m_Stats.m_Errors);
// a graph with errors must not be executed.
bool FgCompile(FrameGraph& graph, FgPool& pool);
// Releases slots idle for FG_POOL_IDLE_FRAMES frames and returns the indices released (the executor frees their textures).
std::vector<u32> FgTrimPool(FgPool& pool);

// ------------------------------------------------------------------------------------------------ looking at it
// Plain data for a UI: passes, resources and lifetimes. The editor draws it later; nothing here depends on ImGui.
struct FgDebugPass
{
    std::string m_Name;
    bool m_Culled = false;
    i32 m_Group = -1;
    bool m_MergedIntoEarlier = false;
    std::vector<std::string> m_Writes;
    std::vector<std::string> m_Reads;
};

struct FgDebugResource
{
    std::string m_Name;
    u32 m_Width = 0;
    u32 m_Height = 0;
    FgFormat m_Format = FgFormat::RGBA8;
    u64 m_Bytes = 0;
    bool m_Imported = false;
    bool m_Output = false;
    i32 m_FirstGroup = -1;  // lifetime in compiled render passes, -1 = unused (all its users were culled)
    i32 m_LastGroup = -1;
    i32 m_Slot = -1;
    std::vector<std::string> m_SharesSlotWith;  // other transients of this frame in the same slot
};

struct FgDebugGroup
{
    FgPassKind m_Kind = FgPassKind::RENDER;
    std::vector<std::string> m_Passes;
    struct Attachment
    {
        std::string m_Texture;
        FgLoadOp m_Load = FgLoadOp::DONT_CARE;
        FgStoreOp m_Store = FgStoreOp::DONT_CARE;
        u64 m_Bytes = 0;  // memory traffic of this attachment (loaded plus stored)
    };
    std::vector<Attachment> m_Attachments;
};

struct FgDebugView
{
    std::vector<FgDebugPass> m_Passes;
    std::vector<FgDebugResource> m_Resources;
    std::vector<FgDebugGroup> m_Groups;
    std::vector<FgDiagnostic> m_Diagnostics;
    FgStats m_Stats;
};

FgDebugView FgBuildDebugView(const FrameGraph& graph);
// The same as readable text (logs, tests, a first editor panel).
std::string FgDescribe(const FrameGraph& graph);
const char* FgLoadOpName(FgLoadOp op);
const char* FgStoreOpName(FgStoreOp op);
}  // namespace render
