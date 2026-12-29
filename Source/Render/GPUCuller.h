// Source/Render/GPUCuller.h
// GPU-driven culling: five compute kernels (Shaders/Cull.hlsl) cull the instance table on the GPU, compact the visible rows per
// bucket (mesh slot and level of detail) and write one indexed indirect draw per bucket that has visible rows. The CPU does not
// read the visible set. The CPU path (Cull.h) is the default; both give the same visible set (tested).
//
// What SDL GPU can express here, and what it cannot (details in Docs/Benchmarks/Render.md, "GPU-driven tier"):
//
// Can:
//   - Compute pipelines, read-write storage buffers, 32-bit atomics: all the kernels.
//   - Indirect indexed draws, several per call (`draw_count` consecutive commands).
//   - A non-zero `first_instance` in the indirect command, used to point each draw at its bucket of the visible list.
//     It needs drawIndirectFirstInstance on Vulkan (universal on desktop, not on every mobile driver).
//
// Limits:
//   - The draw count comes from the CPU (no count buffer).
//   - It is the number of buckets that can hold rows (CountDrawableBuckets).
//   - The draws of the buckets with visible rows come first, and the draws after them have 0 instances.
//   - No draw ID, mesh shaders, per-draw push constants, bindless descriptor tables or GPU timestamps.
//     Those need the native Vulkan backend.
//     That means descriptor-indexed bindless, vkCmdDrawIndexedIndirectCount and timestamp queries.
//   - The order inside a mesh bucket is not deterministic (atomics), and the CPU sort by material and depth is lost.
//
// Hi-Z occlusion has two phases (see Shaders/Cull.hlsl and Occlusion.h).
//   - Phase 1 culls with the frustum and draws what was drawn last frame (the visibility history).
//   - The depth of those draws is reduced to a pyramid (Shaders/Hiz.hlsl).
//   - That takes up to HIZ_LEVELS_PER_PASS levels per compute pass: 11 levels are 3 passes.
//   - Phase 2 tests the other instances against that pyramid and draws the visible ones.
//   - A last kernel stores the history for the next frame.
//
// The passes are recorded by the renderer as frame graph compute passes (Renderer.cpp).
// The Record* functions below are the bodies.

#pragma once

#include <cstddef>
#include <vector>

#include "Cull.h"
#include "Device.h"
#include "MeshOptimize.h"
#include "Occlusion.h"
#include "RenderTables.h"

#include "Core/BasicTypes.h"

namespace render
{
	inline constexpr u32 CULL_THREADS_PER_GROUP = 64; // threads per group in Cull.hlsl
	// The most instance rows the kernels take: one dispatch covers them all, and every device guarantees only 65535 groups
	// along one axis (Vulkan maxComputeWorkGroupCount, Direct3D 12).
	inline constexpr u32 MAX_CULL_ROWS = 65535u * CULL_THREADS_PER_GROUP;
	// threads of the one CSOffsets group (the prefix scan over the buckets)
	inline constexpr u32 CULL_OFFSETS_THREADS = 256;
	inline constexpr u32 CULL_KERNEL_COUNT = 5; // reset, count, offsets, scatter, history
	// the first four run per phase, the history kernel once after phase 2
	inline constexpr u32 CULL_PHASE_KERNEL_COUNT = 4;
	inline constexpr u32 CULL_OUTPUT_SET_COUNT = 2; // phase 1 (or the single phase) and phase 2
	// The state buffer of an output set, in u32 words: one count per bucket, one offset per bucket, then the extra words
	// (the draw count is the count buffer of the indirect draw). A bucket is a (level of detail, mesh slot) pair, numbered
	// level * mesh slot count + mesh slot, so level 0 comes first and a scene without levels has one bucket per slot at the
	// start. Shaders/Cull.hlsl holds the same numbers.
	inline constexpr u32 CULL_STATE_WORDS_PER_SLOT = 2; // count, offset
	inline constexpr u32 CULL_STATE_EXTRA_WORDS = 4;
	// the extra words, counted from the end of the offsets
	inline constexpr u32 CULL_STATE_TOTAL = 0;
	inline constexpr u32 CULL_STATE_FRUSTUM_COUNT = 1;
	inline constexpr u32 CULL_STATE_NOT_OCCLUDED_COUNT = 2;
	inline constexpr u32 CULL_STATE_DRAW_COUNT = 3;

	// Buckets (and indirect draws) of `meshSlotCount` mesh slots.
	constexpr u32 GPUCullBucketCount(u32 meshSlotCount)
	{
		return meshSlotCount * MAX_GPU_LOD_COUNT;
	}

	// Where the extra word `word` (CULL_STATE_TOTAL ...) is in a state buffer; with CULL_STATE_EXTRA_WORDS, the word count.
	constexpr u32 GPUCullStateExtraWord(u32 bucketCount, u32 word)
	{
		return bucketCount * CULL_STATE_WORDS_PER_SLOT + word;
	}

	// Which culling path a frame uses. AUTO = the GPU path when the scene is big enough to pay for it (GPU_CULL_MIN_INSTANCES,
	// from Docs/Benchmarks/Render.md). ChooseCullMode turns a request and the device's probe into one of these.
	enum class CullMode : u8
	{
		CPU,
		GPU,
		AUTO,
	};

	// measured crossover, see Docs/Benchmarks/Render.md: AUTO switches to the GPU path at this many instance rows
	inline constexpr u32 GPU_CULL_MIN_INSTANCES = 30000;
	// AUTO's hysteresis: once on the GPU path it stays there down to this many rows (80% of the crossover), so a scene near
	// the line does not flip between the paths every frame
	inline constexpr u32 GPU_CULL_STAY_MIN_INSTANCES = 24000;
	static_assert(GPU_CULL_STAY_MIN_INSTANCES < GPU_CULL_MIN_INSTANCES, "the way down is below the way up");

	// AUTO's path for a frame of `instanceRowCount` rows: GPU from GPU_CULL_MIN_INSTANCES; a renderer whose last AUTO frame
	// took the GPU path (`wasGpuCulled`) keeps it down to GPU_CULL_STAY_MIN_INSTANCES.
	constexpr bool ShouldAutoUseGPUCulling(u32 instanceRowCount, bool wasGpuCulled)
	{
		return instanceRowCount >= (wasGpuCulled ? GPU_CULL_STAY_MIN_INSTANCES : GPU_CULL_MIN_INSTANCES);
	}

	struct GPUCullingProbe
	{
		bool m_IsSupported = false; // the compute pipelines were created on this device
		// supported, with indirect draw: the GPU path is the better default
		bool m_IsRecommended = false;
		// recommended at every scene size (mobile: less CPU time at 10,000 instances), not only from GPU_CULL_MIN_INSTANCES
		bool m_IsFasterAtAnySize = false;
		const char* m_Reason = "";
	};

	// Which test a culling phase applies (CullParameters::mode in Cull.hlsl).
	enum class GPUCullPhase : u32
	{
		FRUSTUM_ONLY = 0, // the plain tier: frustum and pass mask
		OCCLUSION_PHASE_1 = 1, // frustum and drawn last frame
		OCCLUSION_PHASE_2 = 2, // frustum, not drawn in phase 1, not hidden by the pyramid
	};

	// The uniform block of the culling kernels: the ONE definition on the C++ side, mirrored by `CullParameters` in
	// Shaders/Cull.hlsl (same field order; a float4 array packs like f32[4 * n]). The offsets are checked here; change both together.
	struct GPUCullParameters
	{
		f32 m_Planes[24]; // six planes (a, b, c, d)
		f32 m_ViewProjectionRows[16]; // row-major view-projection
		u32 m_InstanceCount;
		u32 m_MeshSlotCount;
		u32 m_PassBit;
		u32 m_Mode; // GPUCullPhase
		u32 m_DepthWidth;
		u32 m_DepthHeight;
		u32 m_LevelCount;
		f32 m_DepthBias;
		f32 m_CameraPosition[3];
		f32 m_PixelsPerWorldUnit; // viewport height * projection[1][1] / 2
		f32 m_LodMaxErrorPixels; // 0 = always the full mesh
		u32 m_Padding[3];
	};

	static_assert(sizeof(GPUCullParameters) == 224, "Cull.hlsl CullParameters is 224 bytes");
	static_assert(offsetof(GPUCullParameters, m_ViewProjectionRows) == 96, "after six float4 planes");
	static_assert(offsetof(GPUCullParameters, m_InstanceCount) == 160, "after four float4 matrix rows");
	static_assert(offsetof(GPUCullParameters, m_DepthWidth) == 176, "second float4 of scalars");
	static_assert(offsetof(GPUCullParameters, m_DepthBias) == 188, "last scalar");
	static_assert(offsetof(GPUCullParameters, m_CameraPosition) == 192, "float3 and a scalar share a register");
	static_assert(offsetof(GPUCullParameters, m_LodMaxErrorPixels) == 208, "after the projection scale");

	// What one phase produces: the counters, the compacted rows and the indirect draws.
	struct GPUCullOutputs
	{
		// counts and offsets per bucket, then the extra words (CULL_STATE_TOTAL ...)
		BufferHandle m_State;
		BufferHandle m_VisibleRows; // visible instance rows, grouped per mesh
		// one indexed indirect draw command per bucket (layout of VkDrawIndexedIndirectCommand)
		BufferHandle m_DrawArguments;
	};

	// The depth pyramid the occlusion test reads (the levels are the frame graph's transient textures of this frame).
	struct GPUCullPyramid
	{
		TextureHandle m_Levels[HIZ_MAX_LEVELS];
		u32 m_LevelCount = 0;
		u32 m_DepthWidth = 0;
		u32 m_DepthHeight = 0;
		f32 m_DepthBias = HIZ_DEPTH_BIAS; // OcclusionSettings::m_DepthBias
	};

	struct GPUCuller
	{
		Device* m_Device = nullptr;
		// reset, count, offsets, scatter, history
		ComputePipelineHandle m_Kernels[CULL_KERNEL_COUNT];
		// up to HIZ_LEVELS_PER_PASS pyramid levels (Hiz.hlsl CSBuildLevels)
		ComputePipelineHandle m_HizKernel;
		BufferHandle m_CullRecords; // CullRecordGPU per instance row
		BufferHandle m_MeshRecords; // MeshRecordGPU per mesh slot
		// [0]: the single phase or phase 1, [1]: phase 2 (created on demand)
		GPUCullOutputs m_Outputs[CULL_OUTPUT_SET_COUNT];
		// one u32 per instance row: 1 = drawn / visible last frame (zeroed when created)
		BufferHandle m_History;
		// Two u32 per instance row: the row's bucket and its position in it, kept by the count kernel for the scatter kernel of
		// the same phase. The phases run one after the other, so they share it.
		BufferHandle m_BucketPositions;
		TextureHandle m_DummyLevel; // 1x1 R32F bound to pyramid slots nobody reads
		// 1x1 R32F storage textures bound to the write slots of a Hi-Z pass that has fewer than HIZ_LEVELS_PER_PASS levels (one per
		// slot: a texture is bound to one slot of a pass at most); the kernel writes nothing to them.
		TextureHandle m_HizSpareLevels[HIZ_LEVELS_PER_PASS - 1];
		u32 m_MeshSlotCount = 0;
		u32 m_BucketCount = 0; // GPUCullBucketCount(m_MeshSlotCount)
		// The buckets whose mesh has that level (CountDrawableBuckets of the packed mesh records, counted when the meshes change):
		// the most draws the compaction can write, so the most an indirect draw without a count buffer has to issue.
		u32 m_DrawableBucketCount = 0;
		u32 m_RowCount = 0; // rows uploaded
		// The view the level of detail is chosen for: the target height in pixels (set by the renderer each frame) and the largest
		// error in pixels a simplified level may show (0 = always the full mesh).
		u32 m_ViewportHeight = 1080;
		f32 m_LodMaxErrorPixels = LOD_MAX_ERROR_PIXELS; // one constant, MeshOptimize.h
		std::vector<MeshRecordGPU> m_MeshStaging;
		u32 m_MeshVersion = 0xffffffffu;
		// MeshTable::m_TableId the mesh records were packed from (0 = none yet)
		u64 m_MeshTableId = 0;
	};

	// Loads Cull.CS*.{spv,dxil} and Hiz.CSBuildLevels.{spv,dxil} from `shaderDirectory` and creates the pipelines. False
	// (nothing created) when the blobs or the pipelines are missing: the capability probe uses this.
	bool CreateGPUCuller(GPUCuller& culler, Device& device, const char* shaderDirectory);

	// Capability probe: tries to create the compute pipelines, then RecommendGPUCullingForDevice. On a software rasteriser
	// (Capabilities::m_DeviceType CPU) it builds no pipeline: creating the culling pipelines can hang the Android emulator's
	// SwiftShader, and a synchronous pipeline creation cannot be given a time limit.
	GPUCullingProbe ProbeGPUCulling(Device& device, const char* shaderDir);

	// The verdict for a device with `capabilities` on `platform` (SDL_GetPlatform()'s name, may be null): a software
	// rasteriser (DeviceType::CPU) is neither supported nor recommended, so --cull auto takes the CPU path (an explicit
	// --cull gpu still takes the GPU path); any other device gets RecommendGPUCulling with its indirect draw support.
	GPUCullingProbe RecommendGPUCullingForDevice(const Capabilities& capabilities, const char* platform);

	// The probe's verdict once the compute pipelines exist: supported and recommended with indirect draw, on desktop and on
	// mobile (Android, OpenHarmony/HarmonyOS, iOS; measured on one Android phone only, a Pixel 6 Pro with an Arm Mali GPU, at
	// 10,000 instances, where it took less CPU time than the CPU path); without indirect draw the GPU path cannot draw.
	// `platform` is SDL_GetPlatform()'s name (may be null).
	GPUCullingProbe RecommendGPUCulling(bool supportsIndirectDraw, const char* platform);

	// The culling path for a request ("cpu", "gpu" or "auto"; anything else is taken as "auto") on a device `probe` describes:
	// cpu and gpu are taken as asked. auto follows the probe: not recommended, the CPU path; recommended, the GPU path (GPU on
	// a device where it is faster at any size, mobile; AUTO elsewhere, which switches at GPU_CULL_MIN_INSTANCES).
	CullMode ChooseCullMode(const char* request, const GPUCullingProbe& probe);

	void DestroyGPUCuller(GPUCuller& culler);

	// Uploads the cull records of `ranges` (all rows when `uploadsAllRows`) and the mesh records, growing the GPU buffers as
	// needed. Needs a frame (BeginFrame).
	// `needsSecondPhase` also creates the second output set and the visibility history (occlusion culling).
	// False (and logged) when a buffer could not be grown or the table has more than MAX_CULL_ROWS rows: nothing of the
	// failed table is uploaded, so do not record the cull.
	bool UploadCullTables
	(
		GPUCuller& culler,
		const MeshTable& meshes,
		const InstanceTable& instances,
		bool uploadsAllRows,
		const std::vector<RowRange>& ranges,
		bool needsSecondPhase = false
	);

	// Records the four compute passes (reset, count, offsets, scatter) of one phase into the frame's command buffer; the result is in
	// culler.m_Outputs[0] (phases FRUSTUM_ONLY and OCCLUSION_PHASE_1) or [1] (OCCLUSION_PHASE_2). Does not flush uploads (the frame
	// graph's transfer pass does). `pyramid` is read by phase 2 only (null = none: every instance passes).
	bool RecordGPUCullPhase(GPUCuller& culler, const CullView& view, GPUCullPhase phase, const GPUCullPyramid* pyramid);

	// The history kernel: after phase 2, with the final pyramid. Writes culler.m_History and the counters in outputs [1].
	bool RecordGPUCullHistory(GPUCuller& culler, const CullView& view, const GPUCullPyramid& pyramid);

	// One compute dispatch that builds pyramid levels firstLevel .. firstLevel + levelCount - 1 (levelCount 1 .. HIZ_LEVELS_PER_PASS)
	// of a depth buffer depthWidth x depthHeight into `levels` (one texture per level, sized HizLevelExtent). `source` is the depth
	// buffer when firstLevel is 0, else level firstLevel - 1. Every texel takes the farthest value of the 2 x 2 block below it,
	// exactly as BuildHizPyramid.
	bool RecordHizPass
	(
		GPUCuller& culler,
		TextureHandle source,
		u32 depthWidth,
		u32 depthHeight,
		u32 firstLevel,
		const TextureHandle* levels,
		u32 levelCount
	);

	// The whole pyramid of `levelCount` levels from `depth`: HizPassCount(levelCount) passes of RecordHizPass.
	bool RecordHizPyramid
	(
		GPUCuller& culler,
		TextureHandle depth,
		u32 depthWidth,
		u32 depthHeight,
		const TextureHandle* levels,
		u32 levelCount
	);

	// The single-phase tier in one call: uploads flushed, then FRUSTUM_ONLY.
	bool RecordGPUCull(GPUCuller& culler, const CullView& view);

	// Byte offset of the GPU-written draw count inside an output set's m_State (the count buffer of DrawIndexedIndirectCount).
	u32 GPUCullDrawCountOffset(const GPUCuller& culler);

	// The (level, mesh slot) buckets that can hold rows.
	//
	// What counts:
	//   - Per valid mesh record its full mesh and its simplified levels (at most MAX_GPU_LOD_COUNT - 1).
	//   - Free slots and levels a mesh does not have count nothing.
	//
	// Use:
	//   - It is the maxDrawCount of one phase's DrawIndexedIndirectCount.
	//   - The compaction writes the non-empty buckets' draws first, so the buckets that exist bound the draws.
	//
	// Draws issued:
	//   - With the count tier the GPU-written count stops earlier.
	//   - Without it (SDL GPU, or a device with one draw per indirect call such as Mali-G78) this many draws are issued.
	//   - The empty ones have zero instances.
	//   - They go in as many calls as the device's limit on draws per call needs.
	u32 CountDrawableBuckets(const MeshRecordGPU* records, u32 recordCount);

	// What a readback of the result contains (tests, statistics).
	struct GPUCullReadback
	{
		// per mesh slot, level 0 (the whole count of a mesh without levels)
		std::vector<u32> m_Counts;
		std::vector<u32> m_Offsets; // per mesh slot, level 0
		// per bucket (level * mesh slot count + mesh slot), every level
		std::vector<u32> m_LodCounts;
		u32 m_Total = 0;
		u32 m_FrustumCount = 0; // history kernel: instances inside the frustum (output set 1 only)
		u32 m_NotOccludedCount = 0; // ... of them not hidden by the pyramid
		u32 m_DrawCount = 0; // buckets with visible rows: the GPU-written draw count
		// every draw after m_DrawCount has zero instances (the no-count fallback)
		bool m_AreTrailingDrawsEmpty = true;
		std::vector<u32> m_Visible; // rows, grouped per mesh at m_Offsets
		std::vector<u32> m_DrawInstanceCounts; // per mesh slot, level 0
		std::vector<u32> m_DrawFirstInstances;
	};

	// Queues the readbacks; the data arrives in `raw` after EndFrame, DecodeGPUCull turns it into a GPUCullReadback.
	struct GPUCullReadbackBytes
	{
		std::vector<u8> m_State;
		std::vector<u8> m_Visible;
		std::vector<u8> m_DrawArguments;
	};

	void QueueGPUCullReadback(GPUCuller& culler, GPUCullReadbackBytes& raw, u32 outputSet = 0);

	GPUCullReadback DecodeGPUCull(const GPUCuller& culler, const GPUCullReadbackBytes& raw);
} // namespace render
