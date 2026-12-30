// Source/Render/FrameGraph/FrameGraph.h
// Guide: Docs/Learn/04-FrameGraphAndBackends.md
// A typed frame graph with declare, compile and execute steps, built to suit tile GPUs.
//
// Declare:
//   - Declaration order is the timeline.
//   - Texture handles are typed, with formats and sizes. There are no CPU buffers.
//   - Passes declare what they touch: colour / depth attachments, sampled reads and a readback.
//   - An attachment has a clear value or "load what is there".
//   - Transient textures are created by the pass that writes them first.
//
// Compile:
//   - Culls passes that do not contribute to an output.
//   - Validates read-before-write.
//   - Merges adjacent passes that use the same attachments into one render pass.
//   - Derives each attachment's load / store op.
//   - A transient that nobody reads later is never stored: on a tile GPU it never leaves tile memory.
//   - Assigns transient textures to pool slots by lifetime.
//     Equal format and size with disjoint lifetimes share one slot. Memory aliasing across slots: PlanAliasing below.
//
// Compute and transfer passes:
//   - Buffers are graph resources. They are imported, with a size.
//   - A compute pass reads and writes buffers and storage textures, and samples textures.
//   - The plan derives the barriers between passes: read after write, write after read, write after write.
//   - It refuses a read of something nobody wrote.
//
// Transitions:
//   - Every use of a resource maps to one (stages, access, layout) state through one table.
//     That is FrameGraphUsage and GetUsageState.
//   - Compile walks the passes in order and emits, per compiled pass, the transitions its resources need.
//     They are FrameGraphTransition rows: before state -> after state.
//   - It also emits the transitions that return imported textures to their outside state at the end.
//
// Result:
//   - Plain data that the executor (FrameGraphExecutor.h) and the editor read.
//     It is FrameGraphCompiledPass rows and FrameGraphDebugView.
//   - A pass's lists are ranges (FrameGraphRange) of flat per-graph arrays.
//   - Names are copies in the graph's storage. Callbacks are a function pointer plus a user-data pointer.
//   - ResetFrameGraph clears the arrays and keeps their capacity, so a steady frame declares and compiles without allocating.
//
// This file has no GPU dependency: the planning is tested host-free (Tests/FrameGraphTests.cpp).
//
// USAGE, once per frame. The graph is rebuilt from declarations and the pool persists:
//   render::FrameGraph graph;  render::FrameGraphPool pool;                            // pool outlives frames
//   render::ResetFrameGraph(graph);
//   const render::FrameGraphTexture target = render::ImportTexture(graph, { .m_DebugName = "Preview", .m_Width = 256, .m_Height = 256 }, ...);
//   render::MarkOutput(graph, target);
//   render::AddPass(graph, "Forward",
//       [&](render::FrameGraphPassBuilder& b)
//       {
//           render::WriteColorAttachment(b, target, { .m_HasClear = true });
//           const render::FrameGraphTexture depth = render::CreateTransientTexture(b, { .m_DebugName = "Depth", .m_Width = 256, .m_Height = 256, .m_Format = render::TextureFormat::D32F });
//           render::WriteDepthAttachment(b, depth, { .m_HasClear = true, .m_ClearValue = { { 1.0f } } });
//       },
//       [&](const render::FrameGraphPassContext& c) { /* record draws */ });
//   render::CompileFrameGraph(graph, pool);                       // cull, validate, merge, ops, lifetimes, slots
//   render::DescribeFrameGraph(graph)                              // text of the plan; BuildDebugView(graph) for a UI
//
// A pass with CPU work to do before recording (a cull, a draw stream):
//   - It passes a prepare callback between setup and execute:
//   render::AddPass(graph, "Forward", setup, [&] { /* build the draw stream */ }, [&](const render::FrameGraphPassContext& c) { ... });
//
// Lambdas:
//   - AddPass copies them into the graph's storage.
//   - Without lambdas, use a plain function and a struct of the pass's inputs:
//   render::FrameGraphPassBuilder b = render::BeginPass(graph, "Forward");
//   render::WriteColorAttachment(b, target, { .m_HasClear = true });
//   render::SetPassExecute(b, &RecordForward, &forwardInputs);   // void RecordForward(const FrameGraphPassContext&, void* userData)
//
// Prepare:
//   - After compile, RunFrameGraphPrepares runs the prepare of every surviving pass as one job each.
//     The executor calls it before it records.
//   - A culled pass costs nothing: its prepare is never submitted.
//   - Prepares of one frame may overlap.
//   - So a prepare reads only what its pass declared or what no prepare writes.
//   - It writes only what its own execute reads, and makes no GPU call.

#pragma once

#include <new>
#include <span>
#include <string>
#include <type_traits>
#include <utility>
#include <vector>

#include "../RenderFormat.h"
#include "../ResourceState.h"
#include "../SampleCount.h"

#include "Core/Allocator.h"
#include "Core/Arena.h"
#include "Core/BasicTypes.h"
#include "Reflect/MetaTags.h"

namespace render
{
	inline constexpr u32 FRAME_GRAPH_INVALID_INDEX = 0xffffffffu;
	// an unused pool slot is released after this many frames (TrimPool)
	inline constexpr u32 FRAME_GRAPH_POOL_IDLE_FRAMES = 8;

	// ------------------------------------------------------------------------------------------------ resources
	struct FrameGraphTextureDesc
	{
		const char* m_DebugName = "";
		u32 m_Width = 0;
		u32 m_Height = 0;
		TextureFormat m_Format = TextureFormat::RGBA8;
		// Samples per pixel (SampleCount.h). A multisampled texture is a render pass attachment only: no pass samples, reads as
		// storage or reads back one; an attachment's samples reach a single-sample texture through its resolve target
		// (FrameGraphAttachmentDesc::m_ResolveTarget). Pool slots are shared only between equal counts.
		u32 m_SampleCount = SINGLE_SAMPLE;
		// A compute pass writes it as a storage texture (WriteStorageTexture), the Hi-Z levels: it gets storage usage and
		// the general resting layout. Pool slots are shared only between equal flags; never set on a multisampled texture.
		bool m_IsComputeWritable = false;
	};

	// Every sample counts: a 4-sample target holds four times the bytes of its resolved picture.
	inline u64 TextureBytes(const FrameGraphTextureDesc& desc)
	{
		return TextureLevelBytes(desc.m_Format, desc.m_Width, desc.m_Height) * desc.m_SampleCount;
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

	enum class FrameGraphPassType : u8
	{
		RENDER,
		COPY, // a readback of a texture to the CPU
		COMPUTE, // compute dispatches: the callback records its own compute passes (BeginComputePass; it gets no render pass)
		TRANSFER, // buffer / texture uploads: the callback runs the copies (FlushUploads), it gets no render pass
	};

	struct FrameGraphClearValue
	{
		f32 m_Value[4] = {};
	};

	// What a pass says about an attachment it writes.
	struct FrameGraphAttachmentDesc
	{
		// blends with / draws over what is there: the contents must be loaded
		bool m_KeepsContents = false;
		// otherwise, when not loading, the pass overwrites every pixel (DONT_CARE)
		bool m_HasClear = false;
		FrameGraphClearValue m_ClearValue = {};
		// Valid: the attachment is multisampled and the render pass ends by resolving its samples (MSAA resolve).
		//
		// Resolve:
		//   - The target is this single-sample texture of the same format and size, resolved with m_ResolveMode.
		//   - The pass writes the target (every pixel, so nothing of it is loaded).
		//   - The samples themselves are stored only when a later pass loads them.
		//   - So on a tile GPU an attachment that is only resolved never leaves tile memory.
		//
		// Limits:
		//   - Passes merge only when they resolve into the same target.
		//   - A depth resolve needs a device with Capabilities::m_SupportsDepthResolveMax.
		//   - The caller checks that, because the graph has no device.
		FrameGraphTexture m_ResolveTarget = {};
		// AVERAGE for a colour attachment, MAX for a depth attachment (the farthest sample under forward Z); compile refuses
		// any other pairing (SAMPLE_COUNT_MISMATCH).
		ResolveMode m_ResolveMode = ResolveMode::AVERAGE;
	};

	// ------------------------------------------------------------------------------------------------ the graph
	struct FrameGraphPassContext;
	struct RenderContext; // RenderSystems.h: the application's job system, passed down
	// A pass's callbacks are plain function pointers with a user-data pointer (a struct of the pass's own inputs). AddPass also takes
	// any callable (a lambda): it copies it into the graph's storage (FrameGraphStorage) and stores a function that calls the copy.
	using FrameGraphExecuteFunction = void (*)(const FrameGraphPassContext& context, void* userData);
	using FrameGraphPrepareFunction = void (*)(void* userData);

	// A run of rows in one of the graph's flat arrays: rows [m_First, m_First + m_Count). Every list a pass or a compiled pass owns
	// is one range, so a pass row is plain data and the debugger shows the rows it names (FrameGraph.natvis).
	struct FrameGraphRange
	{
		u32 m_First = 0;
		u32 m_Count = 0;
	};

	// The range must lie within rows; the span is invalidated when its elements are erased or rows is reallocated or destroyed.
	template <typename T>
	std::span<const T> GetRows(const std::vector<T>& rows, FrameGraphRange range)
	{
		return std::span<const T>(rows.data() + range.m_First, range.m_Count);
	}

	// The range must lie within rows; the span is invalidated when its elements are erased or rows is reallocated or destroyed.
	template <typename T>
	std::span<T> GetRows(std::vector<T>& rows, FrameGraphRange range)
	{
		return std::span<T>(rows.data() + range.m_First, range.m_Count);
	}

	struct FrameGraphTextureRecord
	{
		FrameGraphTextureDesc m_Desc; // m_DebugName is a copy in the graph's storage
		bool m_IsImported = false;
		// imported only: holds valid pixels before the frame (a persistent target we load from)
		bool m_HasContent = false;
		u64 m_ExternalHandle = 0; // imported only: the executor's handle for the external texture
		// Filled by compile.
		bool m_IsOutput = false;
		i32 m_FirstCompiledPass = -1; // lifetime in render-pass groups, -1 = unused this frame
		i32 m_LastCompiledPass = -1;
		i32 m_PoolSlot = -1; // pool slot of a transient
	};

	struct FrameGraphBufferRecord
	{
		FrameGraphBufferDesc m_Desc; // m_DebugName is a copy in the graph's storage
		// holds valid data before the frame (a persistent table, last frame's history)
		bool m_HasContent = false;
		u64 m_ExternalHandle = 0; // the caller's handle for the GPU buffer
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
		const char* m_Name = ""; // a copy in the graph's storage
		FrameGraphPassType m_Type = FrameGraphPassType::RENDER;
		// What the pass declared: ranges of the graph's per-pass arrays (FrameGraph::m_PassColorAttachments ...).
		FrameGraphRange m_ColorAttachments; // rows of m_PassColorAttachments
		FrameGraphAttachment m_DepthAttachment; // m_Texture invalid = none
		FrameGraphRange m_SampledTextures; // rows of m_PassSampledTextures
		FrameGraphTexture m_ReadbackSource;
		FrameGraphRange m_CreatedTextures; // rows of m_PassCreatedTextures
		// rows of m_PassReadBuffers: storage / indirect / vertex reads
		FrameGraphRange m_ReadBuffers;
		// rows of m_PassWriteBuffers: storage writes, upload targets
		FrameGraphRange m_WriteBuffers;
		FrameGraphRange m_StorageReadTextures; // rows of m_PassStorageReadTextures
		FrameGraphRange m_StorageWriteTextures; // rows of m_PassStorageWriteTextures
		bool m_HasSideEffect = false;
		// A builder of this pass was used after a later pass began: the row was dropped and compile fails.
		bool m_HasLateDeclaration = false;
		// null = the pass has no CPU work before recording
		FrameGraphPrepareFunction m_Prepare = nullptr;
		void* m_PrepareData = nullptr;
		FrameGraphExecuteFunction m_Execute = nullptr;
		void* m_ExecuteData = nullptr;
		// Filled by compile.
		bool m_IsCulled = true;
		i32 m_CompiledPass = -1; // the render pass (or copy) this pass ended up in
	};

	struct FrameGraphDiagnostic
	{
		enum class Code : u8
		{
			READ_BEFORE_WRITE, // a pass reads a texture no earlier pass writes (and it has no content to start with)
			FEEDBACK_LOOP, // a pass samples a texture it also writes
			INVALID_TEXTURE_HANDLE, // a handle that does not belong to this frame's graph
			INVALID_BUFFER_HANDLE, // the same for a buffer
			OUT_OF_MEMORY, // the frame allocator passed to CompileFrameGraph ran out
			DECLARATION_OUTSIDE_SETUP, // a pass declared a resource after a later pass had begun
			// A pass's attachments differ in sample count, a resolve is not multisampled into single-sample of the same
			// format and size or has the wrong mode for its attachment (colour AVERAGE, depth MAX), or a multisampled
			// texture is sampled, read as storage or read back.
			SAMPLE_COUNT_MISMATCH,
		};
		Code m_Code = Code::READ_BEFORE_WRITE;
		// All three point into the graph's storage (or at a literal): a diagnostic is a plain row, valid until ResetFrameGraph.
		// BuildDebugView copies them into strings for a view that outlives the graph.
		const char* m_PassName = "";
		const char* m_TextureName = "";
		const char* m_Message = "";
	};

	// One attachment of a compiled render pass.
	struct FrameGraphAttachmentPlan
	{
		FrameGraphTexture m_Texture;
		LoadOp m_LoadOp = LoadOp::DONT_CARE;
		StoreOp m_StoreOp = StoreOp::DONT_CARE;
		FrameGraphClearValue m_ClearValue = {};
		// where the samples are resolved when the render pass ends, and how (FrameGraphAttachmentDesc::m_ResolveTarget)
		FrameGraphTexture m_ResolveTarget = {};
		ResolveMode m_ResolveMode = ResolveMode::AVERAGE;
	};

	// A compiled render pass (or copy): one or more declared passes merged.
	struct FrameGraphCompiledPass
	{
		// The transitions to record before this pass: rows [m_FirstTransition, m_FirstTransition + m_TransitionCount) of
		// FrameGraph::m_Transitions.
		u32 m_FirstTransition = 0;
		u32 m_TransitionCount = 0;
		FrameGraphPassType m_Type = FrameGraphPassType::RENDER;
		// rows of FrameGraph::m_CompiledDeclaredPasses: declared pass indices, in order
		FrameGraphRange m_DeclaredPasses;
		FrameGraphRange m_ColorAttachments; // rows of FrameGraph::m_CompiledColorAttachments
		bool m_HasDepth = false;
		FrameGraphAttachmentPlan m_DepthAttachment;
		FrameGraphRange m_SampledTextures; // rows of FrameGraph::m_CompiledSampledTextures
		FrameGraphTexture m_ReadbackSource;
		u32 m_Width = 0;
		u32 m_Height = 0;
	};

	// Why two passes that use the same resource must keep their order.
	//
	// Hazards:
	//   - Read after write: the later pass reads what the earlier one wrote.
	//   - Write after read: the later pass overwrites what the earlier one reads.
	//   - Write after write: the later pass overwrites what the earlier one wrote.
	//
	// Barriers:
	//   - SDL GPU inserts the native transitions itself.
	//   - Native Vulkan places a full barrier at every pass boundary unless it records the planned transitions.
	//     Those are FrameGraphTransition below.
	//   - The plan lists its hazards for validation and the debug view.
	enum class FrameGraphHazard : u8
	{
		READ_AFTER_WRITE,
		WRITE_AFTER_READ,
		WRITE_AFTER_WRITE,
	};

	// One use of a resource by a pass. Each maps to one row of the usage table (GetUsageState): the stages that
	// touch the resource, the access and the texture layout. A compiled pass that uses a resource several ways combines the rows.
	enum class FrameGraphUsage : u8
	{
		COLOR_ATTACHMENT_WRITE, // a colour attachment cleared or overwritten
		COLOR_ATTACHMENT_READ_WRITE, // a colour attachment that keeps its contents (loaded, blended)
		DEPTH_ATTACHMENT, // the depth test reads and writes it, cleared or loaded
		DEPTH_RESOLVE_WRITE, // the single-sample target of a depth resolve, written when the render pass ends
		SAMPLED_IN_RENDER, // sampled by a vertex or fragment shader
		SAMPLED_IN_COMPUTE, // sampled by a compute shader
		STORAGE_READ, // a storage image read by compute
		STORAGE_WRITE, // a storage image written by compute
		READBACK, // copied to the CPU
		TEXTURE_WRITE_IN_TRANSFER, // an upload destination (the upload code moves it to its copy layout and back itself)
		BUFFER_READ_IN_RENDER, // indirect arguments, vertices, indices, storage or uniform reads of a draw
		BUFFER_WRITE_IN_RENDER, // storage writes of a vertex or fragment shader
		BUFFER_READ_IN_COMPUTE, // indirect dispatch arguments, storage or uniform reads of a dispatch
		BUFFER_WRITE_IN_COMPUTE, // storage writes of a dispatch (counters read and write)
		BUFFER_READ_IN_TRANSFER, // a copy source
		BUFFER_WRITE_IN_TRANSFER, // an upload or copy destination
		COUNT,
	};
	inline constexpr u32 FRAME_GRAPH_USAGE_COUNT = static_cast<u32>(FrameGraphUsage::COUNT);

	// The usage table: one (stages, access, layout) row per usage.
	ResourceState GetUsageState(FrameGraphUsage usage);

	const char* UsageName(FrameGraphUsage usage);

	// The state of a resource as it enters the frame (imported, or a transient whose memory an earlier image may have used):
	// anything recorded before may still touch it, and an imported texture is in its outside layout.
	inline constexpr ResourceState FRAME_GRAPH_IMPORTED_ENTRY_STATE =
	{
		.m_Stages = PipelineStageFlags::ALL_COMMANDS,
		.m_Access = AccessFlags::MEMORY_WRITE,
		.m_Layout = TextureLayout::EXTERNAL,
	};
	inline constexpr ResourceState FRAME_GRAPH_TRANSIENT_ENTRY_STATE =
	{
		.m_Stages = PipelineStageFlags::ALL_COMMANDS,
		.m_Access = AccessFlags::MEMORY_WRITE,
		.m_Layout = TextureLayout::UNDEFINED,
	};
	// The state an imported texture leaves the frame in: its outside layout, visible to anything recorded afterwards.
	inline constexpr ResourceState FRAME_GRAPH_IMPORTED_EXIT_STATE =
	{
		.m_Stages = PipelineStageFlags::ALL_COMMANDS,
		.m_Access = AccessFlags::MEMORY_READ |
		AccessFlags::MEMORY_WRITE,
		.m_Layout = TextureLayout::EXTERNAL,
	};

	// One planned transition: before a compiled pass, resource m_Resource moves from the state its earlier uses left it in to the
	// state this pass needs. A backend that records barriers turns each row into one buffer or image barrier.
	// A before layout of UNDEFINED discards the contents (a transient written first, an attachment that is cleared or overwritten).
	struct FrameGraphTransition
	{
		bool m_IsBuffer = false; // otherwise a texture
		u32 m_Resource = 0; // buffer or texture index of the graph
		ResourceState m_Before;
		ResourceState m_After;
	};

	struct FrameGraphBarrier
	{
		bool m_IsBuffer = false; // otherwise a texture
		u32 m_Resource = 0; // buffer or texture index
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
		u32 m_RenderPassCount = 0; // after merging
		u32 m_CopyPassCount = 0;
		u32 m_ComputePassCount = 0;
		u32 m_TransferPassCount = 0;
		u32 m_BufferCount = 0;
		u32 m_BarrierCount = 0;
		u32 m_TransitionCount = 0; // planned transitions, the exit transitions included
		u32 m_MergedPassCount = 0; // declared passes that joined an earlier render pass
		// bytes loaded from + stored to memory by attachments (tile memory traffic not counted)
		u64 m_AttachmentBytes = 0;
		u32 m_TransientTextureCount = 0;
		u64 m_TransientBytes = 0; // as declared, before pool reuse
		u32 m_UsedPoolSlotCount = 0;
		u64 m_PoolBytesUsed = 0; // what the used slots hold, after reuse
		u32 m_ErrorCount = 0;
		// The work compile did to find what depends on what: one per pass and resource row each time it looks at them, one
		// per pool slot it sorts into the free lists or moves between them (the planned transitions are not counted). It grows
		// with the declarations, not with their square; the scale test holds it under a ceiling.
		u64 m_CompileOperationCount = 0;
	};

	// The pool of transient textures that persists across frames. A slot is a texture description plus a "busy until" marker that
	// compile resets every frame; the executor keeps the GPU texture of slot i at the same index.
	struct FrameGraphPoolSlot
	{
		FrameGraphTextureDesc m_Desc;
		bool m_IsAlive = false;
		i32 m_BusyUntilCompiledPass = -1; // within the frame being compiled
		u32 m_IdleFrames = 0; // frames since the slot was last used
		u32 m_UseCountThisFrame = 0;
	};

	struct FrameGraphPool
	{
		std::vector<FrameGraphPoolSlot> m_Slots;
	};

	// What the graph keeps besides its rows: copies of the names it was given and of the callables AddPass stored.
	//
	// Memory:
	//   - All of it is in one virtual arena, core::Arena.
	//   - The arena is reserved on first use and committed as it fills, so addresses never move.
	//   - ResetFrameGraph rewinds it and keeps its pages, so a steady frame allocates nothing.
	//
	// Destructors:
	//   - Callables that need one (a lambda that captured a std::vector by value) are listed and destroyed on reset.
	//   - Most capture references or pointers and need none.
	//
	// address space only; a frame uses a few KiB
	inline constexpr u64 FRAME_GRAPH_STORAGE_RESERVE_BYTES = 64ull * 1024 * 1024;

	struct FrameGraphStorageDestructor
	{
		void (*m_Destroy)(void* object) = nullptr;
		void* m_Object = nullptr;
	};

	struct FrameGraphStorage
	{
		core::Arena m_Arena;
		std::vector<FrameGraphStorageDestructor> m_Destructors;

		FrameGraphStorage() = default;

		FrameGraphStorage(const FrameGraphStorage&) = delete;

		FrameGraphStorage& operator=(const FrameGraphStorage&) = delete;

		FrameGraphStorage(FrameGraphStorage&& other) noexcept;

		FrameGraphStorage& operator=(FrameGraphStorage&& other) noexcept;

		~FrameGraphStorage();
	};

	struct FrameGraph
	{
		std::vector<FrameGraphTextureRecord> m_Textures;
		std::vector<FrameGraphBufferRecord> m_Buffers;
		std::vector<FrameGraphPassRecord> m_Passes;
		// What the passes declared, one flat array per kind; each pass owns one range of each (FrameGraphPassRecord). A pass's
		// rows are contiguous because a pass declares everything inside its setup, before the next pass is added.
		std::vector<FrameGraphAttachment> m_PassColorAttachments;
		std::vector<FrameGraphTexture> m_PassSampledTextures;
		std::vector<FrameGraphTexture> m_PassCreatedTextures;
		std::vector<FrameGraphBuffer> m_PassReadBuffers;
		std::vector<FrameGraphBuffer> m_PassWriteBuffers;
		std::vector<FrameGraphTexture> m_PassStorageReadTextures;
		std::vector<FrameGraphTexture> m_PassStorageWriteTextures;
		std::vector<FrameGraphBarrier> m_Barriers;
		// Planned transitions, in recording order: each compiled pass owns a range (FrameGraphCompiledPass::m_FirstTransition),
		// then the exit transitions of imported textures (m_FirstExitTransition .. the end).
		std::vector<FrameGraphTransition> m_Transitions;
		u32 m_FirstExitTransition = 0;
		std::vector<FrameGraphTexture> m_Outputs;
		std::vector<FrameGraphCompiledPass> m_CompiledPasses;
		// The lists of the compiled passes, one flat array per kind (FrameGraphCompiledPass ranges).
		std::vector<u32> m_CompiledDeclaredPasses;
		std::vector<FrameGraphAttachmentPlan> m_CompiledColorAttachments;
		std::vector<FrameGraphTexture> m_CompiledSampledTextures;
		std::vector<FrameGraphDiagnostic> m_Diagnostics;
		FrameGraphStats m_Stats;
		bool m_IsCompiled = false;
		FrameGraphStorage m_Storage;
	};

	// Builder handed to a pass's setup callback: the only way a pass declares what it touches.
	struct FrameGraphPassBuilder
	{
		FrameGraph* m_Graph = nullptr;
		u32 m_PassIndex = 0;
	};

	// What the executor hands to a pass's execute callback.
	struct FrameGraphGPUPool;

	struct FrameGraphPassContext
	{
		const FrameGraph* m_Graph = nullptr;
		u32 m_PassIndex = 0;
		// Resolves transient textures: ResolveGraphTexture (FrameGraphExecutor.h). Passes record through the Device command API
		// (the executor has begun the render pass of a render pass; compute and transfer passes begin their own work).
		const FrameGraphGPUPool* m_GpuPool = nullptr;
	};

	// ------------------------------------------------------------------------------------------------ declaring

	// Invalidates this frame's handles and stored callbacks while retaining array capacity.
	void ResetFrameGraph(FrameGraph& graph);

	// An external texture (a persistent target, the back buffer). The executor finds the device texture through
	// `externalHandle`.
	FrameGraphTexture ImportTexture(FrameGraph& graph, const FrameGraphTextureDesc& desc, bool hasContent, u64 externalHandle);

	// An external buffer (a persistent table). `hasContent`: valid data before the frame, so a first read is not an error. A pass that
	// writes an imported buffer is never culled (the data outlives the frame).
	FrameGraphBuffer ImportBuffer(FrameGraph& graph, const FrameGraphBufferDesc& desc, bool hasContent, u64 externalHandle);

	void MarkOutput(FrameGraph& graph, FrameGraphTexture texture);

	// Declaring a pass. BeginPass adds the pass row and returns its builder; every declaration of the pass (attachments, reads,
	// writes) and its callbacks follow before the next BeginPass (a pass's rows are contiguous). AddPass does all of it for one
	// setup callable, run at once, so declarations are visible to later passes immediately.
	FrameGraphPassBuilder BeginPass(FrameGraph& graph, const char* name);

	// userData is borrowed and must remain valid through every execution of this callback.
	void SetPassExecute(FrameGraphPassBuilder& builder, FrameGraphExecuteFunction execute, void* userData);

	// userData is borrowed and must remain valid through every execution of this callback, which may run on a worker.
	void SetPassPrepare(FrameGraphPassBuilder& builder, FrameGraphPrepareFunction prepare, void* userData);

	// Memory in the graph's storage for `size` bytes, valid until the next ResetFrameGraph; `destroy` (may be null) runs on the
	// object there at that reset. nullptr when the storage is full (FRAME_GRAPH_STORAGE_RESERVE_BYTES).
	void* AllocateFrameGraphStorage(FrameGraph& graph, u64 size, u64 alignment, void (*destroy)(void* object));

	namespace detail
	{
		template <typename Callable>
		void CallExecute(const FrameGraphPassContext& context, void* userData)
		{
			(*static_cast<Callable*>(userData))(context);
		}

		template <typename Callable>
		void CallPrepare(void* userData)
		{
			(*static_cast<Callable*>(userData))();
		}

		template <typename Callable>
		void DestroyCallable(void* object)
		{
			static_cast<Callable*>(object)->~Callable();
		}

		// A copy of `callable` in the graph's storage (nullptr when it is full).
		template <typename Callable>
		std::decay_t<Callable>* StoreCallable(FrameGraph& graph, Callable&& callable)
		{
			using Stored = std::decay_t<Callable>;
			void (*destroy)(void*) = std::is_trivially_destructible_v<Stored> ? nullptr : &DestroyCallable<Stored>;
			void* memory = AllocateFrameGraphStorage(graph, sizeof(Stored), alignof(Stored), destroy);

			return memory != nullptr
				? new (memory) Stored(std::forward<Callable>(callable))
				: nullptr;
		}
	} // namespace detail

	// A callable `void(const FrameGraphPassContext&)` as the pass's execute: copied into the graph's storage.
	template <typename Callable>
	void SetPassExecute(FrameGraphPassBuilder& builder, Callable&& execute)
	{
		using Stored = std::decay_t<Callable>;
		Stored* stored = detail::StoreCallable(*builder.m_Graph, std::forward<Callable>(execute));
		SetPassExecute(builder, stored != nullptr ? &detail::CallExecute<Stored> : nullptr, stored);
	}

	// A callable `void()` as the pass's prepare (CPU work before recording, see RunFrameGraphPrepares).
	template <typename Callable>
	void SetPassPrepare(FrameGraphPassBuilder& builder, Callable&& prepare)
	{
		using Stored = std::decay_t<Callable>;
		Stored* stored = detail::StoreCallable(*builder.m_Graph, std::forward<Callable>(prepare));
		SetPassPrepare(builder, stored != nullptr ? &detail::CallPrepare<Stored> : nullptr, stored);
	}

	// Runs `setup(builder)` now and stores a copy of `execute` for later.
	template <typename Setup, typename Execute>
	void AddPass(FrameGraph& graph, const char* name, Setup&& setup, Execute&& execute)
	{
		FrameGraphPassBuilder builder = BeginPass(graph, name);
		setup(builder);
		SetPassExecute(builder, std::forward<Execute>(execute));
	}

	// The same with CPU work to run before recording.
	template <typename Setup, typename Prepare, typename Execute>
	void AddPass(FrameGraph& graph, const char* name, Setup&& setup, Prepare&& prepare, Execute&& execute)
	{
		FrameGraphPassBuilder builder = BeginPass(graph, name);
		setup(builder);
		SetPassPrepare(builder, std::forward<Prepare>(prepare));
		SetPassExecute(builder, std::forward<Execute>(execute));
	}

	// Inside setup:
	// transient; the creating pass must write it first
	FrameGraphTexture CreateTransientTexture(FrameGraphPassBuilder& builder, const FrameGraphTextureDesc& desc);

	void WriteColorAttachment(FrameGraphPassBuilder& builder, FrameGraphTexture texture, const FrameGraphAttachmentDesc& desc);

	void WriteDepthAttachment(FrameGraphPassBuilder& builder, FrameGraphTexture texture, const FrameGraphAttachmentDesc& desc);

	// read as a texture in a shader
	void SampleTexture(FrameGraphPassBuilder& builder, FrameGraphTexture texture);

	// copy to the CPU; makes the pass a copy pass
	void ReadbackTexture(FrameGraphPassBuilder& builder, FrameGraphTexture texture);

	void MarkSideEffect(FrameGraphPassBuilder& builder); // never culled

	// Pass kinds without attachments. Declare what the pass touches with the calls below, then record the work in the callback.
	// COMPUTE or TRANSFER
	void SetPassType(FrameGraphPassBuilder& builder, FrameGraphPassType type);

	// storage read, indirect arguments, vertex data
	void ReadBuffer(FrameGraphPassBuilder& builder, FrameGraphBuffer buffer);

	// storage write, upload destination
	void WriteBuffer(FrameGraphPassBuilder& builder, FrameGraphBuffer buffer);

	void ReadStorageTexture(FrameGraphPassBuilder& builder, FrameGraphTexture texture);

	// a transient is created by the pass that writes it first
	void WriteStorageTexture(FrameGraphPassBuilder& builder, FrameGraphTexture texture);

	// ------------------------------------------------------------------------------------------------ compiling
	// Cull, validate, merge, derive ops, lifetimes, pool slots. Errors are collected in m_Diagnostics
	// (and m_Stats.m_ErrorCount); a graph with errors must not be executed.
	// Temporaries come from `frame` (core::GetFrameAllocator: the per-frame arena,
	// or the heap in AllocatorMode::GLOBAL); the overload without it uses the heap.
	bool CompileFrameGraph(FrameGraph& graph, FrameGraphPool& pool, core::Allocator frame);

	inline bool CompileFrameGraph(FrameGraph& graph, FrameGraphPool& pool)
	{
		return CompileFrameGraph(graph, pool, core::HeapAllocator());
	}

	// Releases slots idle for FRAME_GRAPH_POOL_IDLE_FRAMES frames and puts the indices released into `released` (cleared first, its
	// capacity kept: the executor frees their textures from its own scratch list, so a steady frame allocates nothing).
	void TrimPool(FrameGraphPool& pool, std::vector<u32>& released);

	// The same returning a new list (tests, one-off callers).
	inline std::vector<u32> TrimPool(FrameGraphPool& pool)
	{
		std::vector<u32> released;
		TrimPool(pool, released);

		return released;
	}

	// Submits the prepare of every pass that survived compile as one job on context.m_Jobs, waits for them (the calling thread helps)
	// and returns how many ran. Culled passes are skipped. Without a job system the prepares run here, in plan order, with the same
	// result. Does nothing on a graph that is not compiled or has errors. ExecuteFrameGraph calls this before it records.
	u32 RunFrameGraphPrepares(const FrameGraph& graph, const RenderContext& context);

	// Memory aliasing of pool slots (the executor uses it on native Vulkan with the aliasing tier): every slot used this frame
	// gets an offset in one memory block; two slots whose lifetimes (compiled-pass ranges) overlap never share bytes, two whose
	// lifetimes are disjoint may. Greedy placement, largest first, each at the lowest aligned offset that fits.
	struct FrameGraphAliasingPlan
	{
		std::vector<u64> m_Offsets; // per pool slot
		// per pool slot: 0 = not in the block (unused this frame, or 0 bytes given)
		std::vector<u8> m_IsPlaced;
		u64 m_TotalBytes = 0; // size of the block
		// the sum of the placed slots (what separate allocations would take)
		u64 m_UnaliasedBytes = 0;
	};

	// Working arrays of PlanAliasing; keep one beside the plan and pass it every frame so planning allocates nothing once warm.
	// One per thread: two plans must not share a scratch at the same time.
	struct FrameGraphAliasingScratch
	{
		std::vector<i32> m_FirstCompiledPass; // per pool slot: start of its lifetime, -1 = unused
		std::vector<i32> m_LastCompiledPass;
		std::vector<u32> m_Order; // slots to place, largest first
		std::vector<u32> m_Placed;
		// [offset, end) of the placed slots alive together with the slot being placed
		std::vector<std::pair<u64, u64>> m_Conflicts;
		std::vector<ResourceState> m_SlotStates; // working state for PlanAliasingBarriers
		std::vector<u8> m_SlotHasState;
		// prefix maximum of (offset + size) over placed slots sorted by offset, for binary-searching overlap starts
		std::vector<u64> m_PlacedMaxEnd;
	};

	// `slotBytes` and `slotAlignments` per pool slot (from the device's memory requirements); 0 bytes keeps a slot out.
	// Writes into `plan` (its arrays are reused) with the working arrays in `scratch`.
	void PlanAliasing
	(
		const FrameGraph& graph,
		const std::vector<u64>& slotBytes,
		const std::vector<u64>& slotAlignments,
		FrameGraphAliasingPlan& plan,
		FrameGraphAliasingScratch& scratch
	);

	// The same returning a new plan (tests, one-off callers).
	inline FrameGraphAliasingPlan PlanAliasing
	(
		const FrameGraph& graph,
		const std::vector<u64>& slotBytes,
		const std::vector<u64>& slotAlignments
	)
	{
		FrameGraphAliasingPlan plan;
		FrameGraphAliasingScratch scratch;
		PlanAliasing(graph, slotBytes, slotAlignments, plan, scratch);

		return plan;
	}

	// Physical-memory aliasing handoff barrier emitted before `m_CompiledPass` when a placed pool slot
	// reuses bytes of the aliasing block previously occupied by an earlier placed slot.
	struct FrameGraphAliasBarrier
	{
		u32 m_CompiledPass = 0;
		ResourceState m_Before;
		ResourceState m_After;
	};

	// Computes physical-memory aliasing handoff barriers for `plan` / `slotBytes` against a compiled graph,
	// reusing the working arrays in `scratch` so steady frames allocate nothing.
	void PlanAliasingBarriers
	(
		const FrameGraph& graph,
		const FrameGraphAliasingPlan& plan,
		const std::vector<u64>& slotBytes,
		FrameGraphAliasingScratch& scratch,
		std::vector<FrameGraphAliasBarrier>& out
	);

	// Convenience overload for tests and one-off callers.
	inline void PlanAliasingBarriers
	(
		const FrameGraph& graph,
		const FrameGraphAliasingPlan& plan,
		const std::vector<u64>& slotBytes,
		std::vector<FrameGraphAliasBarrier>& out
	)
	{
		FrameGraphAliasingScratch scratch;
		PlanAliasingBarriers(graph, plan, slotBytes, scratch, out);
	}

	// Computes imported-resource exit transitions from the recorded prefix of `recordedTransitionGroupCount`
	// compiled passes (used when an early BeginRenderPass failure aborts the remaining groups).
	void PlanPrefixExitTransitions
	(
		const FrameGraph& graph,
		u32 recordedTransitionGroupCount,
		FrameGraphAliasingScratch& scratch,
		std::vector<FrameGraphTransition>& out
	);

	// ------------------------------------------------------------------------------------------------ looking at it
	// Plain data for a UI: passes, resources and lifetimes (the editor's Frame Graph panel draws it); nothing here
	// depends on ImGui.
	struct FrameGraphDebugPass
	{
		std::string m_Name;
		FrameGraphPassType m_Type = FrameGraphPassType::RENDER;
		bool m_IsCulled = false;
		i32 m_CompiledPass = -1;
		bool m_IsMergedIntoEarlier = false;
		std::vector<std::string> m_Writes; // textures and buffers, attachments and storage
		std::vector<std::string> m_Reads;
	};

	struct FrameGraphDebugBuffer
	{
		std::string m_Name;
		u64 m_Size = 0;
		bool m_HasContent = false;
		i32 m_FirstCompiledPass = -1; // -1 = unused (all its users were culled)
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
		TextureFormat m_Format = TextureFormat::RGBA8;
		u32 m_SampleCount = SINGLE_SAMPLE;
		u64 m_Bytes = 0;
		bool m_IsImported = false;
		bool m_IsOutput = false;
		// lifetime in compiled render passes, -1 = unused (all its users were culled)
		i32 m_FirstCompiledPass = -1;
		i32 m_LastCompiledPass = -1;
		i32 m_PoolSlot = -1;
		// other transients of this frame in the same slot
		std::vector<std::string> m_SharesSlotWith;
	};

	struct FrameGraphDebugCompiledPass
	{
		FrameGraphPassType m_Type = FrameGraphPassType::RENDER;
		std::vector<std::string> m_PassNames;

		struct Attachment
		{
			std::string m_TextureName;
			LoadOp m_LoadOp = LoadOp::DONT_CARE;
			StoreOp m_StoreOp = StoreOp::DONT_CARE;
			u64 m_Bytes = 0; // memory traffic of this attachment (loaded plus stored)
		};

		std::vector<Attachment> m_Attachments;
	};

	// A diagnostic as strings, so a view stays valid after the graph is reset.
	struct FrameGraphDebugDiagnostic
	{
		FrameGraphDiagnostic::Code m_Code = FrameGraphDiagnostic::Code::READ_BEFORE_WRITE;
		std::string m_PassName;
		std::string m_TextureName;
		std::string m_Message;
	};

	struct FrameGraphDebugView
	{
		std::vector<FrameGraphDebugPass> m_Passes;
		std::vector<FrameGraphDebugTexture> m_Textures;
		std::vector<FrameGraphDebugBuffer> m_Buffers;
		std::vector<FrameGraphDebugBarrier> m_Barriers;
		std::vector<FrameGraphDebugCompiledPass> m_CompiledPasses;
		std::vector<FrameGraphDebugDiagnostic> m_Diagnostics;
		FrameGraphStats m_Stats;
	};

	// Copies the graph data into a view that can outlive the graph.
	FrameGraphDebugView BuildDebugView(const FrameGraph& graph);

	// A number that changes when something BuildDebugView would show changes.
	//
	// How it works:
	//   - A UI can tell whether the view it holds is current without building another.
	//   - It reads the graph's rows in place and allocates nothing.
	//
	// Not in the number:
	//   - External handles, callbacks and the planned transitions. They are not in the view either.
	//   - m_CompileOperationCount, which measures compile and not the plan.
	//     It differs with what the pool held before.
	//
	// Any other field added to the view is added here.
	u64 HashFrameGraphPlan(const FrameGraph& graph);

	// The same as readable text (logs, tests).
	std::string DescribeFrameGraph(const FrameGraph& graph);

	const char* LoadOpName(LoadOp op);

	const char* StoreOpName(StoreOp op);

	const char* PassTypeName(FrameGraphPassType type);

	const char* HazardName(FrameGraphHazard hazard);
} // namespace render
