// Source/Render/GpuCuller.h
// GPU-driven culling: four compute kernels (Shaders/Cull.hlsl) cull the instance table on the GPU, compact the
// visible rows per mesh and write one indexed indirect draw per mesh slot, so the CPU never sees the visible set. It is the
// capability tier: the CPU path (Cull.h) stays the default, and the same visible set comes out of both (tested).
//
// What SDL GPU can express here, and what it cannot (details in BENCHMARKS.md, "GPU-driven tier"):
//   * compute pipelines, read-write storage buffers, 32-bit atomics: yes (all four kernels);
//   * indirect indexed draws, several per call (`draw_count` consecutive commands): yes, but the STRING_COUNT comes from the CPU
//     (no count buffer): a mesh nobody sees is a draw with 0 instances, so the draw count is the number of mesh slots;
//   * a non-zero `first_instance` in the indirect command: used to point each draw at its bucket of the visible list; needs
//     drawIndirectFirstInstance on Vulkan (universal on desktop, not on every mobile driver);
//   * draw ID, mesh shaders, per-draw push constants, bindless descriptor tables, GPU timestamps: no. Those need the native
//     native Vulkan backend (descriptor-indexed bindless, vkCmdDrawIndexedIndirectCount, timestamp queries).
//   * the order inside a mesh bucket is not deterministic (atomics), and the CPU sort by material and depth is lost.
//
// Hi-Z occlusion (two phases, see Shaders/Cull.hlsl and Occlusion.h): phase 1 culls with the frustum and draws what was drawn last
// frame (the visibility history), the depth that drew is reduced to a pyramid (one compute pass per level, every level also
// copied into one atlas texture that the test reads), phase 2 tests the other
// instances against that pyramid and draws what turns out visible, and a last kernel stores the history for the next frame.
// The passes are recorded by the renderer as frame graph compute passes (Renderer.cpp); the Record* functions below are the bodies.
#pragma once

#include <cstddef>
#include <vector>

#include "Cull.h"
#include "Device.h"
#include "Occlusion.h"
#include "SceneTables.h"

#include "Core/BasicTypes.h"

namespace render
{
	constexpr u32 CULL_THREADS_PER_GROUP = 64; // threads per group in Cull.hlsl
	// The most instance rows the kernels take: one dispatch covers them all, and every device guarantees only 65535 groups
	// along one axis (Vulkan maxComputeWorkGroupCount, Direct3D 12).
	constexpr u32 MAX_CULL_ROWS = 65535u * CULL_THREADS_PER_GROUP;
	constexpr u32 CULL_KERNEL_COUNT = 5; // reset, count, offsets, scatter, history
	constexpr u32 CULL_PHASE_KERNEL_COUNT = 4; // the first four run per phase, the history kernel once after phase 2
	constexpr u32 CULL_OUTPUT_SET_COUNT = 2; // phase 1 (or the single phase) and phase 2
	// The state buffer of an output set, in u32 words: one count per mesh slot, one offset per mesh slot, then the extra words
	// (the draw count is the count buffer of the indirect draw). Shaders/Cull.hlsl holds the same numbers.
	constexpr u32 CULL_STATE_WORDS_PER_SLOT = 2; // count, offset
	constexpr u32 CULL_STATE_EXTRA_WORDS = 4;
	constexpr u32 CULL_STATE_TOTAL = 0; // the extra words, counted from the end of the offsets
	constexpr u32 CULL_STATE_FRUSTUM_COUNT = 1;
	constexpr u32 CULL_STATE_NOT_OCCLUDED_COUNT = 2;
	constexpr u32 CULL_STATE_DRAW_COUNT = 3;

	// Where the extra word `word` (CULL_STATE_TOTAL ...) is in a state buffer; with CULL_STATE_EXTRA_WORDS, the word count.
	constexpr u32 GpuCullStateExtraWord(u32 meshSlotCount, u32 word)
	{
		return meshSlotCount * CULL_STATE_WORDS_PER_SLOT + word;
	}

	// Which culling path a frame uses. AUTO = the GPU path only when the probe recommends it and the scene is big enough to pay
	// for it (GPU_CULL_MIN_INSTANCES, from BENCHMARKS.md); the CPU path is the default everywhere and the only one on mobile.
	enum class CullMode : u8
	{
		CPU,
		GPU,
		AUTO,
	};

	constexpr u32 GPU_CULL_MIN_INSTANCES = 30000; // measured crossover, see BENCHMARKS.md

	struct GpuCullingProbe
	{
		bool m_IsSupported = false; // the compute pipelines were created on this device
		bool m_IsRecommended = false; // supported and not a mobile platform: AUTO may pick it
		const char* m_Reason = "";
	};

	// Which test a culling phase applies (CullParameters::mode in Cull.hlsl).
	enum class GpuCullPhase : u32
	{
		FRUSTUM_ONLY = 0, // the plain tier: frustum and pass mask
		OCCLUSION_PHASE_1 = 1, // frustum and drawn last frame
		OCCLUSION_PHASE_2 = 2, // frustum, not drawn in phase 1, not hidden by the pyramid
	};

	// The uniform block of the culling kernels: the ONE definition on the C++ side, mirrored by `CullParameters` in
	// Shaders/Cull.hlsl (same field order; a float4 array packs like f32[4 * n]). The offsets are checked here; change both together.
	struct GpuCullParameters
	{
		f32 m_Planes[24]; // six planes (a, b, c, d)
		f32 m_ViewProjectionRows[16]; // row-major view-projection
		u32 m_InstanceCount;
		u32 m_MeshSlotCount;
		u32 m_PassBit;
		u32 m_Mode; // GpuCullPhase
		u32 m_DepthWidth;
		u32 m_DepthHeight;
		u32 m_LevelCount;
		f32 m_DepthBias;
	};
	static_assert(sizeof(GpuCullParameters) == 192, "Cull.hlsl CullParameters is 192 bytes");
	static_assert(offsetof(GpuCullParameters, m_ViewProjectionRows) == 96, "after six float4 planes");
	static_assert(offsetof(GpuCullParameters, m_InstanceCount) == 160, "after four float4 matrix rows");
	static_assert(offsetof(GpuCullParameters, m_DepthWidth) == 176, "second float4 of scalars");
	static_assert(offsetof(GpuCullParameters, m_DepthBias) == 188, "last scalar");

	// What one phase produces: the counters, the compacted rows and the indirect draws.
	struct GpuCullOutputs
	{
		BufferHandle m_State; // counts and offsets per mesh slot, then the extra words (CULL_STATE_TOTAL ...)
		BufferHandle m_VisibleRows; // visible instance rows, grouped per mesh
		BufferHandle m_DrawArguments; // one SDL_GPUIndexedIndirectDrawCommand per mesh slot
	};

	// The depth pyramid the occlusion test reads: every level in one atlas texture (Occlusion.h HizAtlasLayout), a transient
	// texture of the frame graph written by every level's pass.
	struct GpuCullPyramid
	{
		TextureHandle m_Atlas;
		u32 m_LevelCount = 0;
		u32 m_DepthWidth = 0;
		u32 m_DepthHeight = 0;
		f32 m_DepthBias = HIZ_DEPTH_BIAS; // OcclusionSettings::m_DepthBias
	};

	struct GpuCuller
	{
		Device* m_Device = nullptr;
		ComputePipelineHandle m_Kernels[CULL_KERNEL_COUNT]; // reset, count, offsets, scatter, history
		ComputePipelineHandle m_HizKernel; // one pyramid level (Hiz.hlsl)
		BufferHandle m_CullRecords; // CullRecordGpu per instance row
		BufferHandle m_MeshRecords; // MeshRecordGpu per mesh slot
		GpuCullOutputs
			m_Outputs[CULL_OUTPUT_SET_COUNT]; // [0]: the single phase or phase 1, [1]: phase 2 (created on demand)
		BufferHandle m_History; // one u32 per instance row: 1 = drawn / visible last frame (zeroed when created)
		// One u32 per instance row: the row's position in its mesh's bucket, kept by the count kernel for the scatter kernel of
		// the same phase. The phases run one after the other, so they share it.
		BufferHandle m_BucketPositions;
		TextureHandle m_DummyLevel; // 1x1 R32F bound to the pyramid slot when there is no pyramid (nobody reads it then)
		u32 m_RecordCapacity = 0; // rows
		u32 m_MeshSlotCount = 0;
		u32 m_RowCount = 0; // rows uploaded
		std::vector<MeshRecordGpu> m_MeshStaging;
		u32 m_MeshVersion = 0xffffffffu;
	};

	// Loads Cull.CS*.{spv,dxil} and Hiz.CSBuildLevel.{spv,dxil} from `shaderDir` and creates the pipelines. False (nothing created) when the blobs or the
	// pipelines are missing: the capability probe uses this.
	bool CreateGpuCuller(GpuCuller& culler, Device& device, const char* shaderDirectory);
	// Capability probe: tries to create the compute pipelines. Mobile platforms (Android, OpenHarmony, iOS) are never recommended: the
	// CPU path is the default there until the GPU path is measured on a device (untested on mobile).
	GpuCullingProbe ProbeGpuCulling(Device& device, const char* shaderDir);
	void DestroyGpuCuller(GpuCuller& culler);

	// Uploads the cull records of `ranges` (all rows when `allRows`) and the mesh infos, growing the GPU buffers as needed. Needs
	// a frame (BeginFrame). `meshVersion` is MeshTable::m_GeometryVersion.
	// `needsSecondPhase` also creates the second output set and the visibility history (occlusion culling).
	// False (and logged) when a buffer could not be grown or the table has more than MAX_CULL_ROWS rows: nothing of the
	// failed table is uploaded, so do not record the cull.
	bool UploadCullTables(
		GpuCuller& culler,
		const MeshTable& meshes,
		const InstanceTable& instances,
		bool uploadsAllRows,
		const std::vector<RowRange>& ranges,
		bool needsSecondPhase = false
	);

	// Records the four compute passes (reset, count, offsets, scatter) of one phase into the frame's command buffer; the result is in
	// culler.m_Outputs[0] (phases FRUSTUM_ONLY and OCCLUSION_PHASE_1) or [1] (OCCLUSION_PHASE_2). Does not flush uploads (the frame
	// graph's transfer pass does). `pyramid` is read by phase 2 only (null = none: every instance passes).
	bool RecordGpuCullPhase(GpuCuller& culler, const CullView& view, GpuCullPhase phase, const GpuCullPyramid* pyramid);
	// The history kernel: after phase 2, with the final pyramid. Writes culler.m_History and the counters in outputs [1].
	bool RecordGpuCullHistory(GpuCuller& culler, const CullView& view, const GpuCullPyramid& pyramid);
	// One pyramid level: the farthest value of every 2 x 2 block of `source` (the depth buffer or the level below) into
	// `destination` and into `atlas` at (atlasOriginX, atlasOriginY), the level's place in MakeHizAtlasLayout.
	bool RecordHizLevel(
		GpuCuller& culler,
		TextureHandle source,
		u32 sourceWidth,
		u32 sourceHeight,
		TextureHandle destination,
		u32 destinationWidth,
		u32 destinationHeight,
		TextureHandle atlas,
		u32 atlasOriginX,
		u32 atlasOriginY
	);
	// The single-phase tier in one call: uploads flushed, then FRUSTUM_ONLY (what the test and the first version used).
	bool RecordGpuCull(GpuCuller& culler, const CullView& view);
	// Byte offset of the GPU-written draw count inside an output set's m_State (the count buffer of DrawIndexedIndirectCount).
	u32 GpuCullDrawCountOffset(const GpuCuller& culler);

	// What a readback of the result contains (tests, statistics).
	struct GpuCullReadback
	{
		std::vector<u32> m_Counts; // per mesh slot
		std::vector<u32> m_Offsets; // per mesh slot
		u32 m_Total = 0;
		u32 m_FrustumCount = 0; // history kernel: instances inside the frustum (output set 1 only)
		u32 m_NotOccludedCount = 0; // ... of them not hidden by the pyramid
		u32 m_DrawCount = 0; // non-empty mesh slots: the GPU-written draw count
		bool m_AreTrailingDrawsEmpty = true; // every draw after m_DrawCount has zero instances (the no-count fallback)
		std::vector<u32> m_Visible; // rows, grouped per mesh at m_Offsets
		std::vector<u32> m_DrawInstanceCounts;
		std::vector<u32> m_DrawFirstInstances;
	};
	// Queues the readbacks; the data arrives in `raw` after EndFrame, DecodeGpuCull turns it into a GpuCullReadback.
	struct GpuCullReadbackBytes
	{
		std::vector<u8> m_State;
		std::vector<u8> m_Visible;
		std::vector<u8> m_DrawArguments;
	};
	void QueueGpuCullReadback(GpuCuller& culler, GpuCullReadbackBytes& raw, u32 outputSet = 0);
	// Visibility history of the instance rows (1 = drawn / visible), for tests.
	void QueueHistoryReadback(GpuCuller& culler, std::vector<u8>* destination);
	GpuCullReadback DecodeGpuCull(const GpuCuller& culler, const GpuCullReadbackBytes& raw);
} // namespace render
