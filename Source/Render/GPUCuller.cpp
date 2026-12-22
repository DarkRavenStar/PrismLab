// Source/Render/GPUCuller.cpp
// GPU frustum and Hi-Z occlusion culling and compaction on compute (both backends), with compacted draws and a GPU-written
// draw count.

#include "GPUCuller.h"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <span>

#include "SDL3/SDL.h"

#include "BufferGrowth.h"
#include "ShaderBlobs.h"

#include "Core/Log.h"
#include "Profile/Profile.h"

namespace
{

	constexpr u32 MIN_BUFFER_BYTES = 256;
	constexpr u32 DRAW_ARGUMENTS_BYTES = sizeof(render::DrawIndexedArguments);
	constexpr u32 READ_ONLY_BUFFER_COUNT = 2; // records, meshes
	// state, visible, args, history, bucket positions
	constexpr u32 READ_WRITE_BUFFER_COUNT = 5;
	constexpr u32 HIZ_THREAD_GROUP_SIZE = 8; // Hiz.hlsl: 8 x 8 threads per group
	// Hiz.hlsl: texels of a pass's first level per group and side (8 threads x 4 texels)
	constexpr u32 HIZ_PASS_TILE = 32;
	static_assert(render::HIZ_LEVELS_PER_PASS <= render::MAX_BOUND_STORAGE_TEXTURES);

	// Hiz.hlsl PassParameters
	struct HizPassParameters
	{
		u32 m_SourceWidth;
		u32 m_SourceHeight;
		u32 m_Padding[2];
		// width and height per level of the pass; 0 x 0 for a slot without a level
		u32 m_Extents[render::HIZ_LEVELS_PER_PASS][2];
	};

	static_assert(sizeof(HizPassParameters) == 48);

	const char* const KERNEL_NAMES[render::CULL_KERNEL_COUNT] = { "CSReset",
		"CSCount",
		"CSOffsets",
		"CSScatter",
		"CSHistory" };
	// the count kernel for devices with the wave-ops tier: one atomic per bucket and wave (Cull.hlsl)
	const char* const WAVE_COUNT_KERNEL_NAME = "CSCountWave";
	// the history kernel for the same devices: at most two atomics per wave (Cull.hlsl)
	const char* const WAVE_HISTORY_KERNEL_NAME = "CSHistoryWave";
	constexpr u32 KERNEL_COUNT = 1; // index of CSCount
	constexpr u32 KERNEL_OFFSETS = 2; // index of CSOffsets (a single group)
	constexpr u32 KERNEL_HISTORY = 4;

	// The entry point of kernel `k`: the wave variants of the count and history kernels on devices with the wave-ops tier.
	const char* KernelEntryName(u32 k, bool usesWaveOps)
	{
		if (usesWaveOps && k == KERNEL_COUNT)
		{
			return WAVE_COUNT_KERNEL_NAME;
		}

		if (usesWaveOps && k == KERNEL_HISTORY)
		{
			return WAVE_HISTORY_KERNEL_NAME;
		}

		return KERNEL_NAMES[k];
	}

	// Makes `handle` a buffer of at least `bytes` (grown by half, BufferGrowth.h); the culler keeps no capacity of its own, so
	// the current size comes from the buffer record.
	core::BufferGrowth EnsureBuffer(
		render::Device& device,
		render::BufferHandle& handle,
		u64 bytes,
		u32 usage,
		const char* name
	)
	{
		const render::BufferResource* current = core::FindHandlePoolItem(device.m_Buffers, handle);
		u32 capacity = current != nullptr ? current->m_Size : 0;

		return GrowBuffer(device, handle, capacity, bytes, usage, name);
	}

	// Zeroes a new history buffer: nothing was drawn "last frame". When the upload fails the buffer is released, so the next
	// frame creates and zeroes it again; a kept one would stay undefined memory.
	bool ZeroNewHistory(render::GPUCuller& culler)
	{
		render::Device& device = *culler.m_Device;
		// The record exists: GrowBuffer just made it.
		const std::vector<u8> zeros(core::FindHandlePoolItem(device.m_Buffers, culler.m_History)->m_Size, 0);

		if (UploadToBuffer(device, culler.m_History, 0, zeros.data(), static_cast<u32>(zeros.size())))
		{
			return true;
		}

		DestroyBuffer(device, culler.m_History);
		culler.m_History = {};

		return false;
	}

	u32 StateWords(const render::GPUCuller& culler)
	{
		return render::GPUCullStateExtraWord(culler.m_BucketCount, render::CULL_STATE_EXTRA_WORDS);
	}

	// False when one of the three could not be grown.
	bool EnsureOutputs(render::GPUCuller& culler, render::GPUCullOutputs& outputs, u32 rows, const char* suffix)
	{
		render::Device& device = *culler.m_Device;
		char name[48];
		std::snprintf(name, sizeof name, "CullState%s", suffix);
		// The state is also the count buffer of the indirect-count draw.
		const core::BufferGrowth state = EnsureBuffer
		(
			device,
			outputs.m_State,
			static_cast<u64>(StateWords(culler)) * 4,
			render::BUFFER_USAGE_COMPUTE_WRITE | render::BUFFER_USAGE_INDIRECT,
			name
		);

		std::snprintf(name, sizeof name, "CullVisible%s", suffix);
		const core::BufferGrowth visible = EnsureBuffer
		(
			device,
			outputs.m_VisibleRows,
			static_cast<u64>(std::max(rows, 1u)) * 4,
			render::BUFFER_USAGE_COMPUTE_WRITE | render::BUFFER_USAGE_VERTEX,
			name
		);

		std::snprintf(name, sizeof name, "CullArgs%s", suffix);
		const core::BufferGrowth arguments = EnsureBuffer
		(
			device,
			outputs.m_DrawArguments,
			static_cast<u64>(std::max(culler.m_BucketCount, 1u)) * DRAW_ARGUMENTS_BYTES,
			render::BUFFER_USAGE_COMPUTE_WRITE | render::BUFFER_USAGE_INDIRECT,
			name
		);

		return state != core::BufferGrowth::FAILED && visible != core::BufferGrowth::FAILED &&
			arguments != core::BufferGrowth::FAILED;
	}

	void DestroyOutputs(render::Device& device, render::GPUCullOutputs& outputs)
	{
		DestroyBuffer(device, outputs.m_State);
		DestroyBuffer(device, outputs.m_VisibleRows);
		DestroyBuffer(device, outputs.m_DrawArguments);
	}

	// Fills the 12 pyramid sampler slots: the frame's levels, the dummy texture where there is none.
	void FillPyramidBindings(
		const render::GPUCuller& culler,
		const render::GPUCullPyramid* pyramid,
		render::TextureHandle (&bindings)[render::HIZ_MAX_LEVELS]
	)
	{
		const render::Device& device = *culler.m_Device;

		for (u32 level = 0; level < render::HIZ_MAX_LEVELS; ++level)
		{
			bindings[level] = culler.m_DummyLevel;

			if (pyramid == nullptr || level >= pyramid->m_LevelCount)
			{
				continue;
			}

			const render::TextureHandle levelTexture = pyramid->m_Levels[level];
			const bool hasLevel = core::FindHandlePoolItem(device.m_Textures, levelTexture) != nullptr;
			bindings[level] = hasLevel ? levelTexture : culler.m_DummyLevel;
		}
	}

	// Records one compute pass per listed kernel over the culler's resources.
	bool RecordKernels(
		render::GPUCuller& culler,
		const render::CullView& view,
		render::GPUCullPhase phase,
		const render::GPUCullPyramid* pyramid,
		const render::GPUCullOutputs& outputs,
		const u32* kernels,
		u32 kernelCount
	)
	{
		render::Device& device = *culler.m_Device;
		render::GPUCullParameters parameters = {};
		parameters.m_DepthBias = render::HIZ_DEPTH_BIAS;
		std::memcpy(parameters.m_Planes, view.m_Frustum.m_Planes, sizeof parameters.m_Planes);
		std::memcpy(parameters.m_ViewProjectionRows, view.m_ViewProjection.m_Values, sizeof parameters.m_ViewProjectionRows);

		parameters.m_InstanceCount = culler.m_RowCount;
		parameters.m_MeshSlotCount = culler.m_MeshSlotCount;
		parameters.m_CameraPosition[0] = view.m_CameraPosition.x;
		parameters.m_CameraPosition[1] = view.m_CameraPosition.y;
		parameters.m_CameraPosition[2] = view.m_CameraPosition.z;
		parameters.m_LodMaxErrorPixels = culler.m_LodMaxErrorPixels;
		{
			// projection[1][1] is the length of the second row's xyz (the view matrix is a rotation and a translation)
			const f32* row = parameters.m_ViewProjectionRows + 4;
			const f32 projectionScale = std::sqrt(row[0] * row[0] + row[1] * row[1] + row[2] * row[2]);

			parameters.m_PixelsPerWorldUnit = projectionScale * static_cast<f32>(culler.m_ViewportHeight) * 0.5f;
		}
		parameters.m_PassBit = render::PassBit(view.m_Pass);
		parameters.m_Mode = static_cast<u32>(phase);

		if (pyramid != nullptr)
		{
			parameters.m_DepthWidth = pyramid->m_DepthWidth;
			parameters.m_DepthHeight = pyramid->m_DepthHeight;
			parameters.m_LevelCount = pyramid->m_LevelCount;
			parameters.m_DepthBias = pyramid->m_DepthBias;
		}

		const render::BufferHandle readOnly[READ_ONLY_BUFFER_COUNT] = { culler.m_CullRecords,
			culler.m_MeshRecords };

		const render::BufferHandle readWrite[READ_WRITE_BUFFER_COUNT] =
		{
			outputs.m_State,
			outputs.m_VisibleRows,
			outputs.m_DrawArguments,
			culler.m_History,
			culler.m_BucketPositions,
		};

		render::TextureHandle levelBindings[render::HIZ_MAX_LEVELS];
		FillPyramidBindings(culler, pyramid, levelBindings);
		const u32 rowGroups = (culler.m_RowCount + render::CULL_THREADS_PER_GROUP - 1) / render::CULL_THREADS_PER_GROUP;
		const u32 resetGroups = (StateWords(culler) + render::CULL_THREADS_PER_GROUP - 1) / render::CULL_THREADS_PER_GROUP;
		// Native Vulkan with the async-compute tier: a phase that reads no pyramid of this frame (frustum only, occlusion phase 1)
		// goes to the compute queue, and the draws that read its result wait for it through a timeline semaphore.
		// Phase 2 and the history kernel read the pyramid the graphics
		// queue has just built: they stay on the graphics queue. Without the tier both calls do nothing.
		const bool isAsync = pyramid == nullptr;

		if (isAsync)
		{
			BeginAsyncCompute(device);
		}

		PushDebugGroup(device, "GpuCull");
		bool isRecorded = true;

		for (u32 index = 0; index < kernelCount && isRecorded; ++index)
		{
			const u32 k = kernels[index];
			const u32 groups = k == 0 ? resetGroups : (k == KERNEL_OFFSETS ? 1u : rowGroups);
			isRecorded = BeginComputePass(device, readWrite, READ_WRITE_BUFFER_COUNT);

			if (!isRecorded)
			{
				break;
			}

			BindComputePipeline(device, culler.m_Kernels[k]);
			BindComputeTextures(device, 0, levelBindings, render::HIZ_MAX_LEVELS);
			BindComputeStorageBuffers(device, 0, readOnly, READ_ONLY_BUFFER_COUNT);
			PushComputeUniforms(device, 0, &parameters, sizeof parameters);
			Dispatch(device, std::max(groups, 1u), 1, 1);
			EndComputePass(device);
		}

		PopDebugGroup(device);

		if (isAsync)
		{
			EndAsyncCompute(device);
		}

		return isRecorded;
	}

	// The Hi-Z pyramid kernel (Hiz.hlsl CSBuildLevels), its dummy level and the spare levels of a short pass. False when one
	// is missing; the caller destroys the half-made culler.
	bool CreateHizResources(render::GPUCuller& culler, render::Device& device, const char* shaderDir)
	{
		std::vector<u8> spirv;
		std::vector<u8> dxil;

		if (!render::ReadShaderBlobForBackend(shaderDir, "Hiz", "CSBuildLevels", UsesSPIRVShaders(device), spirv, dxil))
		{
			return false;
		}

		culler.m_HizKernel = CreateComputePipeline
		(
			device,
			{ .m_DebugName = "HizBuildLevels",
			  .m_EntryPoint = "CSBuildLevels",
			  .m_Spirv = spirv.data(),
			  .m_SpirvSize = static_cast<u32>(spirv.size()),
			  .m_Dxil = dxil.data(),
			  .m_DxilSize = static_cast<u32>(dxil.size()),
			  .m_SamplerCount = 1,
			  .m_ReadWriteStorageTextureCount = render::HIZ_LEVELS_PER_PASS,
			  .m_UniformBufferCount = 1,
			  .m_ThreadCountX = HIZ_THREAD_GROUP_SIZE,
			  .m_ThreadCountY = HIZ_THREAD_GROUP_SIZE,
			  .m_ThreadCountZ = 1 }
		);

		culler.m_DummyLevel = CreateTexture
		(
			device,
			{
				.m_DebugName = "HizDummy",
				.m_Width = 1,
				.m_Height = 1,
				.m_Format = render::TextureFormat::R32F,
				.m_IsComputeWritable = true,
			}
		);

		const bool hasHizKernel = !core::IsNullHandle(culler.m_HizKernel);
		const bool hasDummyLevel = !core::IsNullHandle(culler.m_DummyLevel);

		if (!hasHizKernel || !hasDummyLevel)
		{
			return false;
		}

		for (render::TextureHandle& spare : culler.m_HizSpareLevels)
		{
			spare = CreateTexture
			(
				device,
				{
					.m_DebugName = "HizSpareLevel",
					.m_Width = 1,
					.m_Height = 1,
					.m_Format = render::TextureFormat::R32F,
					.m_IsComputeWritable = true,
				}
			);

			if (core::IsNullHandle(spare))
			{
				return false;
			}
		}

		return true;
	}
} // namespace

namespace render
{
	bool CreateGPUCuller(render::GPUCuller& culler, render::Device& device, const char* shaderDir)
	{
		culler = render::GPUCuller{};
		culler.m_Device = &device;
		const bool usesWaveOps = HasTier(device.m_Capabilities, DEVICE_TIER_WAVE_OPS);

		for (u32 k = 0; k < render::CULL_KERNEL_COUNT; ++k)
		{
			const char* const entry = KernelEntryName(k, usesWaveOps);
			std::vector<u8> spirv;
			std::vector<u8> dxil;

			if (!render::ReadShaderBlobForBackend(shaderDir, "Cull", entry, UsesSPIRVShaders(device), spirv, dxil))
			{
				DestroyGPUCuller(culler);

				return false;
			}

			// CSOffsets is one group of CULL_OFFSETS_THREADS
			const u32 threads = (k == KERNEL_OFFSETS) ? CULL_OFFSETS_THREADS : render::CULL_THREADS_PER_GROUP;
			culler.m_Kernels[k] = CreateComputePipeline
			(
				device,
				{ .m_DebugName = entry,
				  .m_EntryPoint = entry,
				  .m_Spirv = spirv.data(),
				  .m_SpirvSize = static_cast<u32>(spirv.size()),
				  .m_Dxil = dxil.data(),
				  .m_DxilSize = static_cast<u32>(dxil.size()),
				  .m_ReadOnlyStorageBufferCount = READ_ONLY_BUFFER_COUNT,
				  .m_ReadWriteStorageBufferCount = READ_WRITE_BUFFER_COUNT,
				  .m_SamplerCount = render::HIZ_MAX_LEVELS,
				  .m_UniformBufferCount = 1,
				  .m_ThreadCountX = threads,
				  .m_ThreadCountY = 1,
				  .m_ThreadCountZ = 1 }
			);

			if (core::IsNullHandle(culler.m_Kernels[k]))
			{
				DestroyGPUCuller(culler);

				return false;
			}
		}

		if (!CreateHizResources(culler, device, shaderDir))
		{
			DestroyGPUCuller(culler);

			return false;
		}

		return true;
	}

	GPUCullingProbe ProbeGPUCulling(render::Device& device, const char* shaderDir)
	{
		const char* const platform = SDL_GetPlatform();
		const bool isSoftwareRasterizer = device.m_Capabilities.m_DeviceType == render::DeviceType::CPU;

		// decided before any pipeline is built: building them is what hangs on a software rasteriser
		if (isSoftwareRasterizer)
		{
			return RecommendGPUCullingForDevice(device.m_Capabilities, platform);
		}

		render::GPUCuller probe;

		if (!CreateGPUCuller(probe, device, shaderDir))
		{
			return
			{
				.m_IsSupported = false,
				.m_IsRecommended = false,
				.m_Reason = "compute culling shaders or compute pipelines are not available",
			};
		}

		DestroyGPUCuller(probe);

		return RecommendGPUCullingForDevice(device.m_Capabilities, platform);
	}

	GPUCullingProbe RecommendGPUCullingForDevice(const render::Capabilities& capabilities, const char* platform)
	{
		if (capabilities.m_DeviceType == render::DeviceType::CPU)
		{
			return
			{
				.m_IsSupported = false,
				.m_IsRecommended = false,
				.m_Reason = "software rasteriser (CPU device type): culling compute pipelines not built",
			};
		}

		return RecommendGPUCulling(capabilities.m_SupportsIndirectDraw, platform);
	}

	// True for the platform names of phones and tablets; a missing name is no mobile platform.
	static bool IsMobilePlatform(const char* platform)
	{
		if (platform == nullptr)
		{
			return false;
		}

		const bool isAndroid = std::strcmp(platform, "Android") == 0;
		const bool isIOS = std::strcmp(platform, "iOS") == 0;
		const bool isOpenHarmony = std::strcmp(platform, "OpenHarmony") == 0;

		return isAndroid || isIOS || isOpenHarmony;
	}

	GPUCullingProbe RecommendGPUCulling(bool supportsIndirectDraw, const char* platform)
	{
		// The GPU path draws from the culling pass's indirect arguments (DrawIndexedIndirectCount; without the
		// indirect-count tier every bucket is drawn with its GPU-written instance count).
		if (!supportsIndirectDraw)
		{
			return
			{
				.m_IsSupported = false,
				.m_IsRecommended = false,
				.m_Reason = "compute pipelines created, but the device has no indirect draw",
			};
		}

		const bool isMobile = IsMobilePlatform(platform);

		if (isMobile)
		{
			// Measured on a Pixel 6 Pro (ARM Mali GPU, Vulkan 1.3.283), stress scene at 10,000 instances, GPU
			// against CPU culling: 3.6x faster wall time, 5.45x faster GPU time and 29.4x less CPU time per frame
			// (Docs/Benchmarks/Render.md). "Any size" rests on that one device and that one size: other mobile GPUs (Adreno,
			// PowerVR, Apple, other Mali) and fewer than 10,000 instances are not measured; there the compute and
			// indirect-draw overhead may not pay.
			return
			{
				.m_IsSupported = true,
				.m_IsRecommended = true,
				.m_IsFasterAtAnySize = true,
				.m_Reason =
				"compute and indirect draw; GPU culling measured faster on a mobile GPU (ARM Mali GPU)",
			};
		}

		return
		{
			.m_IsSupported = true,
			.m_IsRecommended = true,
			.m_Reason = "compute and indirect draw; desktop-class platform",
		};
	}

	CullMode ChooseCullMode(const char* request, const GPUCullingProbe& probe)
	{
		if (request != nullptr)
		{
			const bool isCPURequested = std::strcmp(request, "cpu") == 0;

			if (isCPURequested)
			{
				return CullMode::CPU;
			}

			const bool isGPURequested = std::strcmp(request, "gpu") == 0;

			if (isGPURequested)
			{
				return CullMode::GPU;
			}
		}

		if (!probe.m_IsRecommended)
		{
			return CullMode::CPU;
		}

		return probe.m_IsFasterAtAnySize ? CullMode::GPU : CullMode::AUTO;
	}

	void DestroyGPUCuller(render::GPUCuller& culler)
	{
		if (culler.m_Device != nullptr)
		{
			for (ComputePipelineHandle& kernel : culler.m_Kernels)
			{
				DestroyComputePipeline(*culler.m_Device, kernel);
			}

			DestroyComputePipeline(*culler.m_Device, culler.m_HizKernel);
			DestroyTexture(*culler.m_Device, culler.m_DummyLevel);

			for (render::TextureHandle& spare : culler.m_HizSpareLevels)
			{
				DestroyTexture(*culler.m_Device, spare);
			}

			DestroyBuffer(*culler.m_Device, culler.m_CullRecords);
			DestroyBuffer(*culler.m_Device, culler.m_MeshRecords);
			DestroyBuffer(*culler.m_Device, culler.m_History);
			DestroyBuffer(*culler.m_Device, culler.m_BucketPositions);

			for (render::GPUCullOutputs& outputs : culler.m_Outputs)
			{
				DestroyOutputs(*culler.m_Device, outputs);
			}
		}

		culler = render::GPUCuller{};
	}

	// Packs and uploads one range of instance rows in pieces that fit the upload ring; false when the ring cannot be recycled.
	static bool UploadCullRange(render::GPUCuller& culler, const InstanceTable& instances, const RowRange& range)
	{
		render::Device& device = *culler.m_Device;
		constexpr u32 PIECE_ROWS = UPLOAD_RING_BYTES / sizeof(CullRecordGPU) / 2;

		for (u32 done = 0; done < range.m_Count; done += PIECE_ROWS)
		{
			const RowRange piece =
			{
				.m_First = range.m_First + done,
				.m_Count = std::min(PIECE_ROWS, range.m_Count - done),
			};

			void* target = BeginUploadToBuffer
			(
				device,
				culler.m_CullRecords,
				piece.m_First * static_cast<u32>(sizeof(CullRecordGPU)),
				piece.m_Count * static_cast<u32>(sizeof(CullRecordGPU))
			);

			if (target == nullptr)
			{
				// the ring could not be recycled: nothing to write into, the caller uploads every row again
				return false;
			}

			PackCullRecords(instances, piece, static_cast<CullRecordGPU*>(target));
		}

		return true;
	}

	// Packs the instance rows of `ranges` (every row when `allRows`) into the cull-record buffer, through the upload ring.
	static bool UploadCullRecords(
		render::GPUCuller& culler,
		const InstanceTable& instances,
		bool allRows,
		const std::vector<RowRange>& ranges,
		core::BufferGrowth growth,
		u32 rows
	)
	{
		const bool recreated = growth == core::BufferGrowth::RECREATED;
		// every row: one range on the stack instead of a vector allocated on each such frame
		const RowRange full = { .m_First = 0, .m_Count = rows };
		const std::span<const RowRange> rangesToUpload =
			recreated || allRows ? std::span<const RowRange>(&full, 1) : std::span<const RowRange>(ranges);

		for (const RowRange& range : rangesToUpload)
		{
			const bool isUploaded = UploadCullRange(culler, instances, range);

			if (!isUploaded)
			{
				return false;
			}
		}

		return true;
	}

	// Repacks and uploads the mesh records when the mesh table or its geometry changed.
	static bool UploadMeshRecords(render::GPUCuller& culler, const MeshTable& meshes)
	{
		if (culler.m_MeshTableId == meshes.m_TableId &&
			culler.m_MeshVersion == meshes.m_GeometryVersion)
		{
			return true;
		}

		render::Device& device = *culler.m_Device;
		PackMeshRecordsGPU(meshes, culler.m_MeshStaging);
		culler.m_MeshSlotCount = static_cast<u32>(culler.m_MeshStaging.size());
		culler.m_BucketCount = GPUCullBucketCount(culler.m_MeshSlotCount);
		culler.m_DrawableBucketCount = CountDrawableBuckets(culler.m_MeshStaging.data(), culler.m_MeshSlotCount);
		const u64 meshBytes = static_cast<u64>(culler.m_MeshSlotCount) * sizeof(MeshRecordGPU);

		if (EnsureBuffer(device, culler.m_MeshRecords, meshBytes, BUFFER_USAGE_COMPUTE_READ, "CullMeshes") ==
			core::BufferGrowth::FAILED)
		{
			return false;
		}

		if (!UploadToBuffer(device, culler.m_MeshRecords, 0, culler.m_MeshStaging.data(), static_cast<u32>(meshBytes)))
		{
			return false; // the version stays behind: the records upload again next frame
		}

		culler.m_MeshTableId = meshes.m_TableId;
		culler.m_MeshVersion = meshes.m_GeometryVersion;

		return true;
	}

	// The history buffer: full size (zeroed when new) for the second phase, else a small zeroed one the kernels still bind.
	static bool EnsureCullHistory(render::GPUCuller& culler, u32 rows, bool needsSecondPhase)
	{
		render::Device& device = *culler.m_Device;

		if (needsSecondPhase)
		{
			const u64 historyBytes = static_cast<u64>(std::max(rows, 1u)) * 4;
			const core::BufferGrowth historyGrowth =
				EnsureBuffer(device, culler.m_History, historyBytes, render::BUFFER_USAGE_COMPUTE_WRITE, "CullHistory");

			if (historyGrowth == core::BufferGrowth::FAILED)
			{
				return false;
			}

			if (historyGrowth != core::BufferGrowth::RECREATED)
			{
				return true;
			}

			const bool isNewHistoryZeroed = ZeroNewHistory(culler);

			return isNewHistoryZeroed;
		}

		if (!core::IsNullHandle(culler.m_History))
		{
			return true;
		}

		// The kernels bind the history in every mode: a small zeroed one when occlusion was never asked for.
		const core::BufferGrowth growth =
			EnsureBuffer(device, culler.m_History, MIN_BUFFER_BYTES, render::BUFFER_USAGE_COMPUTE_WRITE, "CullHistory");

		if (growth == core::BufferGrowth::FAILED)
		{
			return false;
		}

		const bool isHistoryZeroed = ZeroNewHistory(culler);

		return isHistoryZeroed;
	}

	bool UploadCullTables(
		render::GPUCuller& culler,
		const MeshTable& meshes,
		const InstanceTable& instances,
		bool allRows,
		const std::vector<RowRange>& ranges,
		bool needsSecondPhase
	)
	{
		PROFILE_ZONE("render::UploadCullTables");
		render::Device& device = *culler.m_Device;
		const u32 rows = InstanceRowCount(instances);

		if (rows > MAX_CULL_ROWS)
		{
			CORE_LOG_ERROR("render: %u instance rows, GPU culling takes at most %u", rows, MAX_CULL_ROWS);

			return false;
		}

		// In u64: the byte size of the rows can pass 4 GiB, which a u32 would wrap while the uploads below use full offsets.
		const core::BufferGrowth growth = EnsureBuffer
		(
			device,
			culler.m_CullRecords,
			static_cast<u64>(rows) * sizeof(CullRecordGPU),
			BUFFER_USAGE_COMPUTE_READ,
			"CullRecords"
		);

		if (growth == core::BufferGrowth::FAILED)
		{
			return false;
		}

		culler.m_RowCount = rows;

		const bool areCullRecordsUploaded = UploadCullRecords(culler, instances, allRows, ranges, growth, rows);

		if (!areCullRecordsUploaded)
		{
			return false;
		}

		const bool areMeshRecordsUploaded = UploadMeshRecords(culler, meshes);

		if (!areMeshRecordsUploaded)
		{
			return false;
		}

		// The outputs: counters per mesh slot, the visible rows (at most one per instance row), one draw per mesh slot.
		if (!EnsureOutputs(culler, culler.m_Outputs[0], rows, ""))
		{
			return false;
		}

		// Not zeroed: the count kernel writes every row's two words (bucket, position) before the scatter kernel reads them.
		constexpr u64 BUCKET_POSITION_WORDS_PER_ROW = 2;
		const u64 bucketPositionBytes = static_cast<u64>(std::max(rows, 1u)) * BUCKET_POSITION_WORDS_PER_ROW * sizeof(u32);

		if (EnsureBuffer
			(
				device,
				culler.m_BucketPositions,
				bucketPositionBytes,
				render::BUFFER_USAGE_COMPUTE_WRITE,
				"CullBucketPositions"
			) == core::BufferGrowth::FAILED)
		{
			return false;
		}

		if (needsSecondPhase)
		{
			const bool hasSecondPhaseOutputs = EnsureOutputs(culler, culler.m_Outputs[1], rows, "Phase2");

			if (!hasSecondPhaseOutputs)
			{
				return false;
			}
		}

		const bool hasCullHistory = EnsureCullHistory(culler, rows, needsSecondPhase);

		return hasCullHistory;
	}

	bool RecordGPUCullPhase(
		render::GPUCuller& culler,
		const render::CullView& view,
		render::GPUCullPhase phase,
		const render::GPUCullPyramid* pyramid
	)
	{
		PROFILE_ZONE("render::RecordGPUCullPhase");
		const u32 kernels[CULL_PHASE_KERNEL_COUNT] = { 0, 1, KERNEL_OFFSETS, 3 };
		const render::GPUCullOutputs& outputs = culler.m_Outputs[phase == render::GPUCullPhase::OCCLUSION_PHASE_2 ? 1 : 0];

		return RecordKernels(culler, view, phase, pyramid, outputs, kernels, CULL_PHASE_KERNEL_COUNT);
	}

	bool RecordGPUCullHistory(render::GPUCuller& culler, const render::CullView& view, const render::GPUCullPyramid& pyramid)
	{
		PROFILE_ZONE("render::RecordGPUCullHistory");
		const u32 kernels[1] = { KERNEL_HISTORY };

		return RecordKernels(culler, view, render::GPUCullPhase::OCCLUSION_PHASE_2, &pyramid, culler.m_Outputs[1], kernels, 1);
	}

	bool RecordHizPass(
		render::GPUCuller& culler,
		render::TextureHandle source,
		u32 depthWidth,
		u32 depthHeight,
		u32 firstLevel,
		const render::TextureHandle* levels,
		u32 levelCount
	)
	{
		PROFILE_ZONE("render::RecordHizPass");
		render::Device& device = *culler.m_Device;

		const bool hasSource = core::FindHandlePoolItem(device.m_Textures, source) != nullptr;

		if (levelCount == 0 || levelCount > render::HIZ_LEVELS_PER_PASS || firstLevel + levelCount > render::HIZ_MAX_LEVELS ||
			!hasSource)
		{
			return false;
		}

		HizPassParameters parameters = {};
		parameters.m_SourceWidth = firstLevel == 0 ? depthWidth : render::HizLevelExtent(depthWidth, firstLevel - 1);

		parameters.m_SourceHeight = firstLevel == 0 ? depthHeight : render::HizLevelExtent(depthHeight, firstLevel - 1);

		render::TextureHandle destinations[render::HIZ_LEVELS_PER_PASS];

		for (u32 slot = 0; slot < render::HIZ_LEVELS_PER_PASS; ++slot)
		{
			if (slot >= levelCount)
			{
				// slot 0 always has a level, so the spares cover slots 1 .. HIZ_LEVELS_PER_PASS - 1
				destinations[slot] = culler.m_HizSpareLevels[slot - 1];
				continue;
			}

			if (core::FindHandlePoolItem(device.m_Textures, levels[slot]) == nullptr)
			{
				return false;
			}

			destinations[slot] = levels[slot];
			parameters.m_Extents[slot][0] = render::HizLevelExtent(depthWidth, firstLevel + slot);
			parameters.m_Extents[slot][1] = render::HizLevelExtent(depthHeight, firstLevel + slot);
		}

		if (!BeginComputePass(device, destinations, render::HIZ_LEVELS_PER_PASS, nullptr, 0))
		{
			CORE_LOG_ERROR("render: Hi-Z compute pass failed");

			return false;
		}

		BindComputePipeline(device, culler.m_HizKernel);
		BindComputeTextures(device, 0, &source, 1);
		PushComputeUniforms(device, 0, &parameters, sizeof parameters);
		Dispatch
		(
			device,
			(parameters.m_Extents[0][0] + HIZ_PASS_TILE - 1) / HIZ_PASS_TILE,
			(parameters.m_Extents[0][1] + HIZ_PASS_TILE - 1) / HIZ_PASS_TILE,
			1
		);

		EndComputePass(device);

		return true;
	}

	bool RecordHizPyramid(
		render::GPUCuller& culler,
		render::TextureHandle depth,
		u32 depthWidth,
		u32 depthHeight,
		const render::TextureHandle* levels,
		u32 levelCount
	)
	{
		for (u32 firstLevel = 0; firstLevel < levelCount; firstLevel += render::HIZ_LEVELS_PER_PASS)
		{
			const u32 count = std::min(levelCount - firstLevel, render::HIZ_LEVELS_PER_PASS);
			const render::TextureHandle source = firstLevel == 0 ? depth : levels[firstLevel - 1];

			if (!RecordHizPass(culler, source, depthWidth, depthHeight, firstLevel, levels + firstLevel, count))
			{
				return false;
			}
		}

		return true;
	}

	bool RecordGPUCull(render::GPUCuller& culler, const render::CullView& view)
	{
		// the tables must be on the GPU before the compute passes read them
		FlushUploads(*culler.m_Device);

		return RecordGPUCullPhase(culler, view, render::GPUCullPhase::FRUSTUM_ONLY, nullptr);
	}

	u32 GPUCullDrawCountOffset(const render::GPUCuller& culler)
	{
		return render::GPUCullStateExtraWord(culler.m_BucketCount, CULL_STATE_DRAW_COUNT) * static_cast<u32>(sizeof(u32));
	}

	u32 CountDrawableBuckets(const MeshRecordGPU* records, u32 recordCount)
	{
		u32 buckets = 0;

		for (u32 slot = 0; slot < recordCount; ++slot)
		{
			// Cull.hlsl SelectLevel picks level k only while k < LOD_COUNT and k <= m_LodCount; CSOffsets draws valid slots only.
			if (records[slot].m_IsValid != 0)
			{
				buckets += 1 + std::min(records[slot].m_LodCount, MAX_GPU_LOD_COUNT - 1);
			}
		}

		return buckets;
	}

	void QueueGPUCullReadback(render::GPUCuller& culler, GPUCullReadbackBytes& raw, u32 outputSet)
	{
		render::Device& device = *culler.m_Device;
		const render::GPUCullOutputs& outputs = culler.m_Outputs[outputSet];
		render::QueueBufferReadback(device, outputs.m_State, StateWords(culler) * 4, &raw.m_State);
		render::QueueBufferReadback(device, outputs.m_VisibleRows, std::max(culler.m_RowCount, 1u) * 4, &raw.m_Visible);

		render::QueueBufferReadback
		(
			device,
			outputs.m_DrawArguments,
			std::max(culler.m_BucketCount, 1u) * DRAW_ARGUMENTS_BYTES,
			&raw.m_DrawArguments
		);
	}

	void QueueHistoryReadback(render::GPUCuller& culler, std::vector<u8>* destination)
	{
		render::QueueBufferReadback(*culler.m_Device, culler.m_History, std::max(culler.m_RowCount, 1u) * 4, destination);
	}

	GPUCullReadback DecodeGPUCull(const render::GPUCuller& culler, const GPUCullReadbackBytes& raw)
	{
		GPUCullReadback out;
		const u32 slots = culler.m_MeshSlotCount;
		const u32 buckets = culler.m_BucketCount;
		std::vector<u32> state; // copied out of the bytes: a u8 vector is not aligned or typed for u32 reads

		if (raw.m_State.size() >= StateWords(culler) * 4)
		{
			state.resize(StateWords(culler));
			std::memcpy(state.data(), raw.m_State.data(), state.size() * 4);
			const u32* stateWords = state.data();

			// level 0 first: the slices of a scene without levels are the whole result
			out.m_Counts.assign(stateWords, stateWords + slots);
			out.m_Offsets.assign(stateWords + buckets, stateWords + buckets + slots);
			out.m_LodCounts.assign(stateWords, stateWords + buckets);
			out.m_Total = stateWords[render::GPUCullStateExtraWord(buckets, CULL_STATE_TOTAL)];
			out.m_FrustumCount = stateWords[render::GPUCullStateExtraWord(buckets, CULL_STATE_FRUSTUM_COUNT)];
			out.m_NotOccludedCount = stateWords[render::GPUCullStateExtraWord(buckets, CULL_STATE_NOT_OCCLUDED_COUNT)];
			out.m_DrawCount = stateWords[render::GPUCullStateExtraWord(buckets, CULL_STATE_DRAW_COUNT)];
		}

		out.m_Visible.resize(std::min<size_t>(out.m_Total, raw.m_Visible.size() / 4));

		if (!out.m_Visible.empty())
		{
			std::memcpy(out.m_Visible.data(), raw.m_Visible.data(), out.m_Visible.size() * 4);
		}

		// The draws are compacted: the k-th draw belongs to the k-th bucket with visible instances; the per-slot view the tests
		// compare is rebuilt from the counters (an empty slot draws nothing and starts at its offset). Level 0 buckets come first,
		// so their draws are the first ones.
		const u32 drawCapacity = static_cast<u32>(raw.m_DrawArguments.size() / DRAW_ARGUMENTS_BYTES);

		std::vector<render::DrawIndexedArguments> drawArguments(drawCapacity);

		if (drawCapacity > 0)
		{
			std::memcpy(drawArguments.data(), raw.m_DrawArguments.data(), drawCapacity * DRAW_ARGUMENTS_BYTES);
		}

		u32 nextDraw = 0;

		for (u32 m = 0; m < slots && m < out.m_Counts.size(); ++m)
		{
			if (out.m_Counts[m] > 0 && nextDraw < drawCapacity && drawArguments[nextDraw].m_IndexCount > 0)
			{
				out.m_DrawInstanceCounts.push_back(drawArguments[nextDraw].m_InstanceCount);
				out.m_DrawFirstInstances.push_back(drawArguments[nextDraw].m_FirstInstance);
				++nextDraw;
				continue;
			}

			out.m_DrawInstanceCounts.push_back(0);
			out.m_DrawFirstInstances.push_back(out.m_Offsets[m]);
		}

		for (u32 d = out.m_DrawCount; d < std::min(buckets, drawCapacity); ++d)
		{
			out.m_AreTrailingDrawsEmpty = out.m_AreTrailingDrawsEmpty && drawArguments[d].m_InstanceCount == 0;
		}

		return out;
	}
} // namespace render
