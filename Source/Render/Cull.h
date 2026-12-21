// Source/Render/Cull.h
// CPU frame preparation: frustum cull over the SOA bounds, 64-bit sort keys, a stable radix sort and the
// delta-encoded draw stream.

#pragma once

#include <vector>

#include "FrameSlots.h"
#include "RenderTables.h"

#include "Core/BasicTypes.h"
#include "Core/Math.h"
#include "Reflect/MetaTags.h"

namespace render
{
	// ------------------------------------------------------------------------------------------------ view
	struct CullView
	{
		core::Frustum m_Frustum;
		// the matrix the frustum came from (the GPU occlusion test projects bounding spheres with it)
		core::Mat4 m_ViewProjection;
		core::Vec3 m_CameraPosition;
		f32 m_FarDistance = 1000.0f; // depth bits of the sort key quantize distance / m_FarDistance
		PassType m_Pass = PassType::FORWARD;
		// Level of detail of the CPU path (SelectInstanceLOD): the mesh table that holds the levels (null = always the full mesh),
		// the largest error in pixels a level may show (0 = always the full mesh; the thermal policy raises it, Thermal.h
		// GetLODErrorScale) and the pixels one world unit covers at depth 1. RenderScene fills them from the renderer.
		const MeshTable* m_Meshes = nullptr;
		f32 m_LodMaxErrorPixels = 0.0f;
		f32 m_PixelsPerWorldUnit = 0.0f;
	};

	CullView MakeCullView(const core::Mat4& viewProjection, core::Vec3 cameraPosition, f32 farDistance, PassType pass);

	// ------------------------------------------------------------------------------------------------ sort key
	// 64-bit key, most significant first: pass | pipeline | mesh | level of detail | material | depth (front to back).
	inline constexpr u32 KEY_BITS_PASS = 4;
	inline constexpr u32 KEY_BITS_PIPELINE = 8;
	inline constexpr u32 KEY_BITS_MESH = 12;
	inline constexpr u32 KEY_BITS_LOD = 2; // level 0 (full mesh) .. MAX_GPU_LOD_COUNT - 1
	inline constexpr u32 KEY_BITS_MATERIAL = 16;
	inline constexpr u32 KEY_BITS_DEPTH = 22;
	static_assert(KEY_BITS_PASS + KEY_BITS_PIPELINE + KEY_BITS_MESH + KEY_BITS_LOD + KEY_BITS_MATERIAL + KEY_BITS_DEPTH == 64);
	static_assert((1u << KEY_BITS_LOD) >= MAX_GPU_LOD_COUNT, "every level fits the key");
	inline constexpr u32 KEY_SHIFT_DEPTH = 0;
	inline constexpr u32 KEY_SHIFT_MATERIAL = KEY_BITS_DEPTH;
	inline constexpr u32 KEY_SHIFT_LOD = KEY_SHIFT_MATERIAL + KEY_BITS_MATERIAL;
	inline constexpr u32 KEY_SHIFT_MESH = KEY_SHIFT_LOD + KEY_BITS_LOD;
	inline constexpr u32 KEY_SHIFT_PIPELINE = KEY_SHIFT_MESH + KEY_BITS_MESH;
	inline constexpr u32 KEY_SHIFT_PASS = KEY_SHIFT_PIPELINE + KEY_BITS_PIPELINE;
	// A draw group is every item with the same pipeline, mesh and level: the key bits above the material.
	inline constexpr u32 KEY_SHIFT_GROUP = KEY_SHIFT_LOD;

	struct SortKeyParts
	{
		u32 m_Pass = 0;
		u32 m_Pipeline = 0;
		u32 m_Mesh = 0;
		u32 m_Lod = 0; // 0 = the full mesh, k > 0 = MeshRecord::m_Lods[k - 1]
		u32 m_Material = 0;
		f32 m_NormalizedDepth = 0.0f; // 0 = at the camera, 1 = at the far distance
	};

	// Depth is clamped to [0, 1]; the other fields are masked to their KEY_BITS_* widths (an oversized value wraps
	// inside its own field and never touches the neighbours).
	u64 MakeSortKey(const SortKeyParts& parts);

	// 1 / farDistance for the normalized depth of the sort key; 0 (every item at depth 0) for a far distance that is not a
	// positive finite number, instead of an infinity or NaN.
	f32 InverseFarDistance(f32 farDistance);

	inline u64 SortKeyGroup(u64 key)
	{
		return key >> KEY_SHIFT_GROUP;
	}

	inline u32 SortKeyPipeline(u64 key)
	{
		return static_cast<u32>(key >> KEY_SHIFT_PIPELINE) & ((1u << KEY_BITS_PIPELINE) - 1u);
	}

	inline u32 SortKeyMesh(u64 key)
	{
		return static_cast<u32>(key >> KEY_SHIFT_MESH) & ((1u << KEY_BITS_MESH) - 1u);
	}

	inline u32 SortKeyLOD(u64 key)
	{
		return static_cast<u32>(key >> KEY_SHIFT_LOD) & ((1u << KEY_BITS_LOD) - 1u);
	}

	// The level of detail of one instance on the CPU path: the coarsest level of its mesh whose projected error stays under
	// view.m_LodMaxErrorPixels, the same choice as SelectLevel in Shaders/Cull.hlsl (depth of the sphere's nearest point along the
	// view axis, error relative to the bounding radius). 0 without view.m_Meshes, with a tolerance of 0, or when the sphere
	// reaches the camera plane.
	u32 SelectInstanceLOD(const InstanceTable& table, const CullView& view, u32 row);

	struct DrawItem
	{
		u64 m_Key = 0;
		u32 m_InstanceRow = 0; // instance table row
	};

	// ------------------------------------------------------------------------------------------------ draw stream
	// One 32-bit word per command: op in the top byte, argument in the low 24 bits. The state commands are emitted only when
	// the state changes from the previous draw; DRAW carries the instance count only, because the first instance is the running
	// total of the previous draws (delta encoding). SET_MESH carries the mesh in its low KEY_BITS_MESH bits and the level of
	// detail above them (EncodeMeshLOD).
	enum class DrawOp : u8
	{
		SET_PIPELINE = 1,
		SET_MESH = 2,
		DRAW = 3,
	};

	inline constexpr u32 DRAW_LIST_ARGUMENT_BITS = 24;
	inline constexpr u32 STREAM_ARGUMENT_MASK = (1u << DRAW_LIST_ARGUMENT_BITS) - 1u;

	inline u32 EncodeDrawListEntry(DrawOp op, u32 argument)
	{
		return (static_cast<u32>(op) << DRAW_LIST_ARGUMENT_BITS) |
			(argument & STREAM_ARGUMENT_MASK);
	}

	inline u32 EncodeMeshLOD(u32 mesh, u32 lod)
	{
		return (mesh & ((1u << KEY_BITS_MESH) - 1u)) | (lod << KEY_BITS_MESH);
	}

	inline u32 MeshOfDrawArgument(u32 argument)
	{
		return argument & ((1u << KEY_BITS_MESH) - 1u);
	}

	inline u32 LODOfDrawArgument(u32 argument)
	{
		return argument >> KEY_BITS_MESH;
	}

	struct DrawList
	{
		std::vector<u32> m_Words;
		// instance table row of each drawn instance, in draw order (the GPU per-draw index list)
		std::vector<u32> m_InstanceRows;
		u32 m_DrawCount = 0;
		u32 m_PipelineChanges = 0;
		u32 m_MeshChanges = 0; // mesh or level-of-detail changes (SET_MESH words)
	};

	// Receives the decoded commands: SetPipeline(id), SetMesh(EncodeMeshLOD(mesh, lod)), Draw(firstInstance, instanceCount).
	template <typename Sink>
	void RunDrawList(const DrawList& stream, Sink& sink)
	{
		u32 firstInstance = 0;

		for (const u32 word : stream.m_Words)
		{
			const u32 arg = word & STREAM_ARGUMENT_MASK;

			switch (static_cast<DrawOp>(word >> DRAW_LIST_ARGUMENT_BITS))
			{
				case DrawOp::SET_PIPELINE: sink.SetPipeline(arg); break;
				case DrawOp::SET_MESH: sink.SetMesh(arg); break;
				case DrawOp::DRAW:
					sink.Draw(firstInstance, arg);
					firstInstance += arg;
					break;
			}
		}
	}

	// ------------------------------------------------------------------------------------------------ steps
	// Row indices of the instances that draw in the view's pass and are inside the frustum, in row order.
	void CullInstances(const InstanceTable& table, const CullView& view, std::vector<u32>& visibleRows);

	// The DrawItem of one visible row: its sort key (camera distance normalised by `inverseFar`, pipeline, mesh, level of detail,
	// material) and the row. BuildDrawItems and DrawItemSystem both call it, so the serial and the parallel path stay byte-equal.
	// A stale or foreign material index falls back to slot 0 (the pool always allocates one) instead of reading past the pool.
	DrawItem MakeDrawItem
	(
		const InstanceTable& table,
		const MaterialTable& materials,
		const CullView& view,
		u32 pass,
		f32 inverseFar,
		u32 row
	);

	// One DrawItem per visible row, with its sort key.
	void BuildDrawItems
	(
		const InstanceTable& table,
		const MaterialTable& materials,
		const CullView& view,
		const std::vector<u32>& visibleRows,
		std::vector<DrawItem>& items
	);

	// Stable LSD radix sort by key (ties keep their input order, so the result is deterministic).
	// `histogram` is the counting scratch (resized here, kept by the caller so a frame allocates nothing once warm; FrameScratch::m_SortHistogram).
	void SortDrawItems(std::vector<DrawItem>& items, std::vector<DrawItem>& scratch, std::vector<u32>& histogram);

	// Replaces the stream; items must be sorted by key so adjacent instances can be grouped.
	void BuildDrawStream(const std::vector<DrawItem>& sortedItems, DrawList& stream);

	// ------------------------------------------------------------------------------------------------ whole step + stats
	META_STRUCT(inspect, stats)

	struct FrameStats
	{
		u32 m_FrameDataSlotCount = 0;
		u32 m_FrameDataPeakBytes[FRAME_SLOT_COUNT] = {};
		u32 m_FrameDataCapacityBytes[FRAME_SLOT_COUNT] = {};
		u32 m_FrameDataRollovers[FRAME_SLOT_COUNT] = {};
		u32 m_FrameDataLifetimePeakBytes = 0;
		u32 m_FrameDataLifetimePeakCapacityBytes = 0;
		u32 m_FrameDataLifetimePeakRollovers = 0;
		u32 m_InstancesTotal = 0;

		META_PROPERTY(plot)
		u32 m_InstancesVisible = 0; // drawn (with GPU occlusion: both phases together)
		// GPU Hi-Z only: in the frustum but hidden behind the depth of this frame (0 otherwise)
		u32 m_InstancesOccluded = 0;

		META_PROPERTY(plot)
		u32 m_DrawCalls = 0;
		u32 m_PipelineChanges = 0;
		u32 m_MeshChanges = 0;
		u32 m_StreamWords = 0;
		u32 m_DirtyRowsUploaded = 0;
		u32 m_BytesUploaded = 0;
		u64 m_TrianglesSubmitted = 0;
		f32 m_CullMs = 0.0f;
		f32 m_SortMs = 0.0f; // key build + radix sort
		f32 m_StreamMs = 0.0f;

		META_PROPERTY(plot)
		f32 m_CpuMs = 0.0f; // cull + sort + stream (what the benchmark reports)
		f32 m_UploadMs = 0.0f;
		f32 m_GpuMs = 0.0f; // 0 when not measured
		// GPU time from timestamps (native Vulkan, timestamps tier); 0 when not measured
		f32 m_GpuTimestampMs = 0.0f;
		u32 m_RenderPasses = 0; // after the frame graph merged passes
		// compute passes of the frame graph (culling phases, pyramid levels, visibility history)
		u32 m_ComputePasses = 0;
		u64 m_AttachmentBytes = 0; // attachment loads + stores the frame graph planned
	};

	struct FrameScratch
	{
		std::vector<u32> m_VisibleRows;
		std::vector<DrawItem> m_Items;
		std::vector<DrawItem> m_SortScratch;
		// counting scratch of the serial SortDrawItems (was a thread_local inside it)
		std::vector<u32> m_SortHistogram;
		// Buffers of the parallel systems (RenderSystems.h); unused by the serial reference functions.
		// phase 1 output: chunk c keeps its rows at [c * minimumItemsPerJob, c * minimumItemsPerJob + count[c])
		std::vector<u32> m_CullSlices;
		std::vector<u32> m_CullCounts; // one padded counter per chunk
		std::vector<u32> m_CullOffsets; // prefix sum of the counts
		std::vector<u32> m_SortHistograms; // [chunk][pass][digit]
		std::vector<u32> m_SortOffsets; // [chunk][digit] for the pass being scattered
	};

	// GetTimeInSeconds() at the four boundaries of one CPU frame preparation.
	struct DrawStreamTimes
	{
		f64 m_Start = 0.0;
		f64 m_Culled = 0.0;
		f64 m_Sorted = 0.0;
		f64 m_Streamed = 0.0;
	};

	// The CPU part of `stats` after a preparation; the serial and the parallel path both end with it.
	void FillDrawStreamStats
	(
		const InstanceTable& table,
		const FrameScratch& scratch,
		const DrawList& stream,
		const DrawStreamTimes& times,
		FrameStats& stats
	);

	// cull -> keys -> sort -> stream, filling the CPU part of `stats`.
	void PrepareDrawStream
	(
		const InstanceTable& table,
		const MaterialTable& materials,
		const CullView& view,
		FrameScratch& scratch,
		DrawList& stream,
		FrameStats& stats
	);

	// Triangles the stream submits (needs the mesh table for the index counts).
	u64 CountStreamTriangles(const DrawList& stream, const MeshTable& meshes);

	// Seconds from a monotonic clock, for the CPU timings above.
	f64 GetTimeInSeconds();
} // namespace render
