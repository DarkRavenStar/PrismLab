// Source/Render/Renderer.cpp
// The CPU-driven forward renderer (SDL GPU and Vulkan backends).
#include "Renderer.h"

#include <algorithm>
#include <cstddef>
#include <cstdio>
#include <cstring>
#include <string>

#include "SDL3/SDL.h"

#include "BufferGrowth.h"
#include "ParticleSystem.h"
#include "ShaderBlobs.h"
#include "Shaders/BindlessTableLayout.hlsli"
#include "Vulkan/VulkanDevice.h"

#include "Core/Log.h"
#include "Profile/Profile.h"

namespace render
{
	namespace
	{
// Layout of the constant buffer in Forward.hlsl.
		struct FrameConstants
		{
			core::Mat4 m_ViewProjection;
			f32 m_CameraPosition[4];
			f32 m_LightDirection[4];
			f32 m_LightColor[4];
			f32 m_AmbientColor[4];
		};
		static_assert(sizeof(FrameConstants) == 128);

		// ForwardBindless.hlsl reads the three tables as raw bytes at the offsets of BindlessTableLayout.hlsli.
		static_assert(sizeof(InstanceGpu) == BINDLESS_INSTANCE_BYTES);
		static_assert(offsetof(InstanceGpu, m_Row0) == BINDLESS_INSTANCE_ROW0_OFFSET);
		static_assert(offsetof(InstanceGpu, m_Row1) == BINDLESS_INSTANCE_ROW1_OFFSET);
		static_assert(offsetof(InstanceGpu, m_Row2) == BINDLESS_INSTANCE_ROW2_OFFSET);
		static_assert(offsetof(InstanceGpu, m_Material) == BINDLESS_INSTANCE_MATERIAL_OFFSET);
		static_assert(sizeof(MaterialGpu) == BINDLESS_MATERIAL_BYTES);
		static_assert(
			offsetof(MaterialGpu, m_BaseColorMetallic) ==
			BINDLESS_MATERIAL_BASE_COLOR_METALLIC_OFFSET
		);
		static_assert(
			offsetof(MaterialGpu, m_RoughnessPadding) == BINDLESS_MATERIAL_ROUGHNESS_OFFSET
		);
		static_assert(sizeof(FrameConstants) == BINDLESS_FRAME_BYTES);
		static_assert(
			offsetof(FrameConstants, m_ViewProjection) == BINDLESS_FRAME_VIEW_PROJECTION_OFFSET
		);
		static_assert(sizeof(core::Mat4) == 4 * BINDLESS_MATRIX_ROW_BYTES);
		static_assert(
			offsetof(FrameConstants, m_CameraPosition) == BINDLESS_FRAME_CAMERA_POSITION_OFFSET
		);
		static_assert(
			offsetof(FrameConstants, m_LightDirection) == BINDLESS_FRAME_LIGHT_DIRECTION_OFFSET
		);
		static_assert(offsetof(FrameConstants, m_LightColor) == BINDLESS_FRAME_LIGHT_COLOR_OFFSET);
		static_assert(
			offsetof(FrameConstants, m_AmbientColor) == BINDLESS_FRAME_AMBIENT_COLOR_OFFSET
		);

		constexpr u32 MIN_BUFFER_BYTES = 256; // SDL does not accept empty buffers
		constexpr u32 VERTEX_STRIDE = sizeof(Vertex);
		constexpr u32 INSTANCE_ROW_STRIDE = sizeof(u32);

		void CopyToFloat4(f32 (&out)[4], core::Vec3 v, f32 w = 0.0f)
		{
			out[0] = v.x;
			out[1] = v.y;
			out[2] = v.z;
			out[3] = w;
		}

		FrameConstants MakeFrameConstants(const ViewParameters& view)
		{
			FrameConstants constants = {};
			constants.m_ViewProjection = view.m_ViewProjection;
			CopyToFloat4(constants.m_CameraPosition, view.m_CameraPosition);
			CopyToFloat4(constants.m_LightDirection, view.m_LightDirection);
			CopyToFloat4(constants.m_LightColor, view.m_LightColor);
			CopyToFloat4(constants.m_AmbientColor, view.m_AmbientColor);

			return constants;
		}

		// Push constants of ForwardBindless.hlsl (BindlessPushConstants): where this frame's tables are.
		struct BindlessPushConstants
		{
			u64 m_Instances = 0;
			u64 m_Materials = 0;
			u64 m_Frame = 0;
			u32 m_InstanceBuffer = 0;
			u32 m_MaterialBuffer = 0;
			u32 m_FrameBuffer = 0;
			// rows of the material table, at least 1: the pixel shader clamps the id to it
			u32 m_MaterialCount = 1;
		};
		static_assert(sizeof(BindlessPushConstants) == 40);

		// Creates the bindless forward pipeline when the device has the tier and the blobs exist; the compat pipeline stays the
		// fallback. Not an error when it is unavailable.
		void CreateBindlessPipeline(
			Renderer& renderer,
			const ShaderBlobs& blobs,
			const GraphicsPipelineDesc& compat
		)
		{
			Device& device = *renderer.m_Device;
			if (!HasTier(device.m_Capabilities, DEVICE_TIER_BINDLESS))
			{
				return;
			}

			const bool usesAddresses = HasTier(device.m_Capabilities, DEVICE_TIER_BUFFER_ADDRESS);
			const std::vector<u8>& vertex = usesAddresses ? blobs.m_BindlessAddressVertexSpirv
														  : blobs.m_BindlessHeapVertexSpirv;
			const std::vector<u8>& fragment = usesAddresses ? blobs.m_BindlessAddressFragmentSpirv
															: blobs.m_BindlessHeapFragmentSpirv;
			if (vertex.empty() || fragment.empty())
			{
				CORE_LOG_WARNING
				(
					"render: bindless forward shaders not found; the compat pipeline is used"
				);

				return;
			}

			renderer.m_BindlessVertexShader = CreateShader
			(
				device,
				{ .m_DebugName = "ForwardBindless.VS",
				  .m_Stage = ShaderStage::VERTEX,
				  .m_EntryPoint = usesAddresses ? "VSBindlessAddress" : "VSBindlessHeap",
				  .m_Spirv = vertex.data(),
				  .m_SpirvSize = static_cast<u32>(vertex.size()) }
			);

			renderer.m_BindlessFragmentShader = CreateShader
			(
				device,
				{ .m_DebugName = "ForwardBindless.PS",
				  .m_Stage = ShaderStage::FRAGMENT,
				  .m_EntryPoint = usesAddresses ? "PSBindlessAddress" : "PSBindlessHeap",
				  .m_Spirv = fragment.data(),
				  .m_SpirvSize = static_cast<u32>(fragment.size()) }
			);

			GraphicsPipelineDesc pipeline = compat;
			pipeline.m_DebugName = usesAddresses ? "ForwardBindlessAddress" : "ForwardBindlessHeap";
			pipeline.m_VertexShader = renderer.m_BindlessVertexShader;
			pipeline.m_FragmentShader = renderer.m_BindlessFragmentShader;
			pipeline.m_IsBindless = true;
			renderer.m_BindlessPipeline = CreateGraphicsPipeline(device, pipeline);
			renderer.m_FrameData = CreateBuffer
			(
				device,
				{
					.m_DebugName = "FrameConstants",
					.m_Size = MIN_BUFFER_BYTES,
					.m_Usage = BUFFER_USAGE_STORAGE_READ,
				}
			);

			renderer.m_UsesBufferAddresses = usesAddresses;
		}

		// A table could not be uploaded (its buffer could not be grown, already logged): the frame is submitted without drawing, so
		// the device is ready for the next one, and RenderScene reports failure.
		bool AbandonFrame(Device& device)
		{
			EndFrame(device, {}, nullptr);

			return false;
		}

		// Receives the decoded draw stream and records the draws.
		struct GpuDrawSink
		{
			Device* m_Device = nullptr;
			const MeshTable* m_Meshes = nullptr;
			const MeshRecord* m_Mesh = nullptr;

			void SetPipeline(u32) {
			} // one pipeline; the pipeline switch is a no-op until materials bring permutations
			void SetMesh(u32 meshIndex)
			{
				m_Mesh = &m_Meshes->m_Pool.m_Items[meshIndex];
			}
			void Draw(u32 firstInstance, u32 instanceCount)
			{
				DrawIndexed
				(
					*m_Device,
					m_Mesh->m_IndexCount,
					instanceCount,
					m_Mesh->m_FirstIndex,
					m_Mesh->m_BaseVertex,
					firstInstance
				);
			}
		};

		TextureHandle CreatePreviewColorTarget(Device& device, u32 width, u32 height)
		{
			return CreateTexture
			(
				device,
				{
					.m_DebugName = "PreviewColor",
					.m_Width = width,
					.m_Height = height,
					.m_Format = TextureFormat::RGBA8,
				}
			);
		}
	} // namespace

	void DefaultShaderDirectory(char* out, u32 size)
	{
		const char* base = SDL_GetBasePath();
		std::snprintf(out, size, "%sshaders", base ? base : "./");
	}

	bool LoadShaderBlobs(const char* directory, bool usesSpirv, ShaderBlobs& blobs)
	{
		blobs = ShaderBlobs{};
		const bool ok = ReadShaderBlobForBackend
						(
							directory,
							"Forward",
							"VSMain",
							usesSpirv,
							blobs.m_VertexSpirv,
							blobs.m_VertexDxil
						) &&
			ReadShaderBlobForBackend
			(
							directory,
							"Forward",
							"PSMain",
							usesSpirv,
							blobs.m_FragmentSpirv,
							blobs.m_FragmentDxil
			);

		// Optional: the packed instance record experiment (Renderer::m_UsesPackedInstances).
		ReadShaderBlobForBackend
		(
			directory,
			"ForwardPacked",
			"VSMainPacked",
			usesSpirv,
			blobs.m_PackedVertexSpirv,
			blobs.m_PackedVertexDxil
		);

		// Optional: only the native Vulkan backend with the bindless tier uses them.
		if (usesSpirv)
		{
			ReadShaderBlob
			(
				directory,
				"ForwardBindless.VSBindlessHeap.spv",
				blobs.m_BindlessHeapVertexSpirv
			);

			ReadShaderBlob
			(
				directory,
				"ForwardBindless.PSBindlessHeap.spv",
				blobs.m_BindlessHeapFragmentSpirv
			);

			ReadShaderBlob
			(
				directory,
				"ForwardBindless.VSBindlessAddress.spv",
				blobs.m_BindlessAddressVertexSpirv
			);

			ReadShaderBlob
			(
				directory,
				"ForwardBindless.PSBindlessAddress.spv",
				blobs.m_BindlessAddressFragmentSpirv
			);
		}

		if (!ok)
		{
			CORE_LOG_WARNING
			(
				"render: shader blobs not found in %s (run Tools/compile_shaders.py; needs DXC from the Vulkan SDK)",
				directory
			);
		}

		return ok;
	}

	GraphicsPipelineDesc MakeForwardPipelineDesc(
		ShaderHandle vertexShader,
		ShaderHandle fragmentShader
	)
	{
		GraphicsPipelineDesc pipeline;
		pipeline.m_DebugName = "forward";
		pipeline.m_VertexShader = vertexShader;
		pipeline.m_FragmentShader = fragmentShader;
		pipeline.m_Slots[0] = { .m_Stride = VERTEX_STRIDE, .m_IsPerInstance = false };
		pipeline.m_Slots[1] = { .m_Stride = INSTANCE_ROW_STRIDE, .m_IsPerInstance = true };
		pipeline.m_SlotCount = 2;
		pipeline.m_Attributes[0] =
		{ .m_Location = 0,
									 .m_Slot = 0,
									 .m_Format = VertexFormat::FLOAT3,
									 .m_Offset = offsetof(Vertex, m_Position) };

		pipeline.m_Attributes[1] =
		{ .m_Location = 1,
									 .m_Slot = 0,
									 .m_Format = VertexFormat::FLOAT3,
									 .m_Offset = offsetof(Vertex, m_Normal) };

		pipeline.m_Attributes[2] =
		{ .m_Location = 2,
									 .m_Slot = 0,
									 .m_Format = VertexFormat::FLOAT2,
									 .m_Offset = offsetof(Vertex, m_Uv) };

		pipeline.m_Attributes[3] =
		{
			.m_Location = 3,
			.m_Slot = 1,
			.m_Format = VertexFormat::UINT1,
			.m_Offset = 0,
		};

		pipeline.m_AttributeCount = 4;

		return pipeline;
	}

	bool CreateRenderer(
		Renderer& renderer,
		Device& device,
		u32 width,
		u32 height,
		const ShaderBlobs& blobs,
		const RenderContext& context
	)
	{
		renderer = Renderer{};
		renderer.m_Device = &device;
		renderer.m_Context = context;
		renderer.m_Width = width;
		renderer.m_Height = height;
		renderer.m_ColorTarget = CreatePreviewColorTarget(device, width, height);
		renderer.m_VertexShader = CreateShader
		(
			device,
			{ .m_DebugName = "forward.VSMain",
			  .m_Stage = ShaderStage::VERTEX,
			  .m_EntryPoint = "VSMain",
			  .m_Spirv = blobs.m_VertexSpirv.data(),
			  .m_SpirvSize = static_cast<u32>(blobs.m_VertexSpirv.size()),
			  .m_Dxil = blobs.m_VertexDxil.data(),
			  .m_DxilSize = static_cast<u32>(blobs.m_VertexDxil.size()),
			  .m_StorageBufferCount = 1,
			  .m_UniformBufferCount = 1 }
		);

		renderer.m_FragmentShader = CreateShader
		(
			device,
			{ .m_DebugName = "forward.PSMain",
			  .m_Stage = ShaderStage::FRAGMENT,
			  .m_EntryPoint = "PSMain",
			  .m_Spirv = blobs.m_FragmentSpirv.data(),
			  .m_SpirvSize = static_cast<u32>(blobs.m_FragmentSpirv.size()),
			  .m_Dxil = blobs.m_FragmentDxil.data(),
			  .m_DxilSize = static_cast<u32>(blobs.m_FragmentDxil.size()),
			  .m_StorageBufferCount = 1,
			  .m_UniformBufferCount = 1 }
		);

		const GraphicsPipelineDesc pipeline =
			MakeForwardPipelineDesc(renderer.m_VertexShader, renderer.m_FragmentShader);

		renderer.m_Pipeline = CreateGraphicsPipeline(device, pipeline);
		CreateBindlessPipeline(renderer, blobs, pipeline);
		if (!blobs.m_PackedVertexSpirv.empty() || !blobs.m_PackedVertexDxil.empty())
		{
			renderer.m_PackedVertexShader = CreateShader
			(
				device,
				{ .m_DebugName = "forward.VSMainPacked",
				  .m_Stage = ShaderStage::VERTEX,
				  .m_EntryPoint = "VSMainPacked",
				  .m_Spirv = blobs.m_PackedVertexSpirv.data(),
				  .m_SpirvSize = static_cast<u32>(blobs.m_PackedVertexSpirv.size()),
				  .m_Dxil = blobs.m_PackedVertexDxil.data(),
				  .m_DxilSize = static_cast<u32>(blobs.m_PackedVertexDxil.size()),
				  .m_StorageBufferCount = 1,
				  .m_UniformBufferCount = 1 }
			);

			GraphicsPipelineDesc packed = pipeline;
			packed.m_DebugName = "forwardPacked";
			packed.m_VertexShader = renderer.m_PackedVertexShader;
			renderer.m_PackedPipeline = CreateGraphicsPipeline(device, packed);
		}

		const bool ok =
			!core::IsNullHandle(renderer.m_ColorTarget) && !core::IsNullHandle(renderer.m_Pipeline);

		if (!ok)
		{
			DestroyRenderer(renderer);
		}

		return ok;
	}

	bool EnableGpuCulling(Renderer& renderer, const char* shaderDir)
	{
		renderer.m_IsGpuCullingReady =
			CreateGpuCuller(renderer.m_GpuCuller, *renderer.m_Device, shaderDir);

		return renderer.m_IsGpuCullingReady;
	}

	void DestroyRenderer(Renderer& renderer)
	{
		if (renderer.m_Device != nullptr)
		{
			Device& device = *renderer.m_Device;
			ClearRendererEnvironment(renderer);
			DestroyBuffer(device, renderer.m_Vertices);
			DestroyBuffer(device, renderer.m_Indices);
			DestroyBuffer(device, renderer.m_Instances);
			DestroyBuffer(device, renderer.m_Materials);
			DestroyBuffer(device, renderer.m_InstanceRows);
			DestroyGraphicsPipeline(device, renderer.m_Pipeline);
			DestroyGraphicsPipeline(device, renderer.m_PackedPipeline);
			DestroyShader(device, renderer.m_PackedVertexShader);
			DestroyGraphicsPipeline(device, renderer.m_BindlessPipeline);
			DestroyShader(device, renderer.m_BindlessVertexShader);
			DestroyShader(device, renderer.m_BindlessFragmentShader);
			DestroyBuffer(device, renderer.m_FrameData);
			DestroyShader(device, renderer.m_VertexShader);
			DestroyShader(device, renderer.m_FragmentShader);
			DestroyTexture(device, renderer.m_ColorTarget);
			DestroyGpuPool(renderer.m_FrameGraphGpuPool, device);
			DestroyGpuCuller(renderer.m_GpuCuller);
		}

		renderer = Renderer{};
	}

	bool ResizeRenderer(Renderer& renderer, u32 width, u32 height)
	{
		if (width == renderer.m_Width && height == renderer.m_Height)
		{
			return true;
		}

		if (renderer.m_Device == nullptr || width == 0 || height == 0)
		{
			return false;
		}

		// The colour target is the only kept resource of the picture's size: depth and the Hi-Z levels are transients of the
		// frame graph, declared from m_Width and m_Height every frame, and the culler's buffers follow the instance count.
		const TextureHandle resized = CreatePreviewColorTarget(*renderer.m_Device, width, height);
		if (core::IsNullHandle(resized))
		{
			return false;
		}

		DestroyTexture(*renderer.m_Device, renderer.m_ColorTarget);
		renderer.m_ColorTarget = resized;
		renderer.m_Width = width;
		renderer.m_Height = height;

		return true;
	}

	void CopyFrameDataStats(const Device& device, FrameStats& stats)
	{
		if (device.m_Backend == DeviceBackend::VULKAN)
		{
			vulkan::CopyFrameDataStats(*device.m_Vulkan, stats);

			return;
		}

		stats.m_FrameDataSlotCount = 0;
		for (u32 slot = 0; slot < FRAME_SLOT_COUNT; ++slot)
		{
			stats.m_FrameDataPeakBytes[slot] = 0;
			stats.m_FrameDataCapacityBytes[slot] = 0;
			stats.m_FrameDataRollovers[slot] = 0;
		}

		stats.m_FrameDataLifetimePeakBytes = 0;
		stats.m_FrameDataLifetimePeakCapacityBytes = 0;
		stats.m_FrameDataLifetimePeakRollovers = 0;
	}

	// What: renders one frame of the scene tables into the renderer's colour target (and optionally reads it back).
	// Where: the stress tool, the preview and the editor feed call it; it is the only place that both reads the tables and talks
	// to the device, so the table code (RenderTables.cpp, Cull.cpp) stays host-free and testable without a GPU.
	// The steps, in order:
	//   1. choose the culling path (DOD CPU path: CullInstances + sort + draw stream; or the GPU-driven tier, GpuCuller.cpp);
	//   2. sync the GPU mirror of the tables, uploading only what changed (geometry/material version numbers, dirty row blocks);
	//   3. build the frame graph (Forward pass writing the colour target, optional Readback pass) and execute it; on the CPU path
	//      the Forward pass's prepare job does the cull, sort and stream, and the Uploads pass then uploads the row list it built;
	//   4. fill FrameStats (timings, counts, bytes) for the stats panel and the benchmarks.
	// The numbers in BENCHMARKS.md call this the "CPU path".
	bool RenderScene(
		Renderer& renderer,
		const MeshTable& meshes,
		const MaterialTable& materials,
		InstanceTable& instances,
		const CullView& cullView,
		const ViewParameters& view,
		FrameStats& stats,
		std::vector<u8>* readback
	)
	{
		PROFILE_ZONE("render::RenderScene");
		if (renderer.m_Context.m_Jobs == nullptr)
		{
			CORE_LOG_ERROR
			(
				"RenderScene: the renderer has no job system (pass a RenderContext to CreateRenderer)"
			);

			return false;
		}

		Device& device = *renderer.m_Device;
		const f64 frameStart = GetTimeInSeconds();
		if (!BeginFrame(device))
		{
			return false;
		}

		// Before either cull path reads the table: rows of a removed mesh would draw the mesh that took its slot.
		HideInstancesOfRemovedMeshes(instances, meshes);

		// The culling path of this frame: GPU when asked for (and available), or when AUTO and the scene is big enough.
		// AUTO's threshold is the measured crossover (BENCHMARKS.md); the CPU (DOD) path wins below it and is the only path on mobile.
		// More rows than one dispatch covers (MAX_CULL_ROWS) take the CPU path whatever was asked for.
		const bool usesGpuCulling = renderer.m_IsGpuCullingReady &&
			InstanceRowCount(instances) <= MAX_CULL_ROWS &&
			(renderer.m_CullMode == CullMode::GPU ||
			 (renderer.m_CullMode == CullMode::AUTO &&
			  InstanceRowCount(instances) >= GPU_CULL_MIN_INSTANCES));

		const bool usesOcclusion = usesGpuCulling && renderer.m_Occlusion.m_IsEnabled;
		// A compiled material brings its own lighting; otherwise an attached environment replaces the directional light.
		const bool usesEnvironment = HasRendererEnvironment(renderer) &&
			core::IsNullHandle(renderer.m_MaterialBinding.m_Pipeline);

		// The packed instance record only where the fixed-shader pipeline draws: the bindless pipeline, the environment's
		// pipeline and a compiled material read the 64-byte InstanceGpu.
		const bool usesPackedInstances = renderer.m_UsesPackedInstances && !usesEnvironment &&
			!core::IsNullHandle(renderer.m_PackedPipeline) &&
			core::IsNullHandle(renderer.m_BindlessPipeline) &&
			core::IsNullHandle(renderer.m_MaterialBinding.m_Pipeline);

		// --- sync the GPU mirror of the tables: only what changed
		// Why: the tables live in CPU memory (the source of truth, edited by the app); the GPU holds a copy. A version number per
		// table says "geometry/materials changed", and the versions of 256-row blocks (RenderTables.h DirtyRows, read through this
		// renderer's own DirtyRowsReader) say which instance rows changed since this renderer last copied them, so
		// a static scene uploads nothing and a moving one uploads only the moved blocks, packed straight into the upload ring.
		const f64 syncStart = GetTimeInSeconds();
		u32 dirtyRows = 0;
		{
			PROFILE_ZONE("render::SyncTables");
			// Sizes in u64 and growth through GrowBuffer (BufferGrowth.h): a table whose buffer cannot be grown is not uploaded
			// (its version stays, so the next frame tries again) and the frame ends without drawing, instead of copying into a
			// buffer that does not exist.
			// Another table than the one copied last (a new scene): its versions mean nothing here, upload it whole.
			if (renderer.m_MeshTableId != meshes.m_TableId)
			{
				renderer.m_MeshTableId = meshes.m_TableId;
				renderer.m_GeometryVersion = NO_GEOMETRY_VERSION;
			}

			if (renderer.m_MaterialTableId != materials.m_TableId)
			{
				renderer.m_MaterialTableId = materials.m_TableId;
				renderer.m_MaterialVersion = NO_MATERIAL_VERSION;
			}

			if (renderer.m_GeometryVersion != meshes.m_GeometryVersion)
			{
				const u64 vertexCount = meshes.m_Vertices.size();
				const u64 indexCount = meshes.m_Indices.size();
				const core::BufferGrowth vertexGrowth = GrowBuffer
				(
					device,
					renderer.m_Vertices,
					renderer.m_VertexBytes,
					vertexCount * sizeof(Vertex),
					BUFFER_USAGE_VERTEX,
					"Vertices"
				);

				const core::BufferGrowth indexGrowth = vertexGrowth == core::BufferGrowth::FAILED
					? core::BufferGrowth::FAILED
					: GrowBuffer
					  (
						  device,
						  renderer.m_Indices,
						  renderer.m_IndexBytes,
						  indexCount * sizeof(u32),
						  BUFFER_USAGE_INDEX,
						  "Indices"
					  );

				if (vertexGrowth == core::BufferGrowth::FAILED ||
					indexGrowth == core::BufferGrowth::FAILED)
				{
					// One buffer may be new and empty already (vertices RECREATED, indices FAILED). Next frame it reads as KEPT,
					// and following the change log would upload only the tail into it: forget the version so it uploads whole.
					renderer.m_GeometryVersion = NO_GEOMETRY_VERSION;

					return AbandonFrame(device);
				}

				bool isGeometryUploaded = true;
				// Only the rows written since the version this renderer holds: streaming N meshes in uploads each once, not the whole
				// table N times, and a mesh that reuses a hole uploads just that hole. A recreated buffer holds nothing, and a
				// renderer that never uploaded or fell behind the table's change log has no list to follow: those upload whole.
				const bool canFollowLog = renderer.m_GeometryVersion != NO_GEOMETRY_VERSION &&
					renderer.m_GeometryVersion >= meshes.m_ChangeLogBaseVersion;
				if (vertexGrowth == core::BufferGrowth::RECREATED || !canFollowLog)
				{
					isGeometryUploaded &= UploadToBuffer
					(
						device,
						renderer.m_Vertices,
						0,
						meshes.m_Vertices.data(),
						static_cast<u32>(vertexCount * sizeof(Vertex))
					);
				}

				if (indexGrowth == core::BufferGrowth::RECREATED || !canFollowLog)
				{
					isGeometryUploaded &= UploadToBuffer
					(
						device,
						renderer.m_Indices,
						0,
						meshes.m_Indices.data(),
						static_cast<u32>(indexCount * sizeof(u32))
					);
				}

				if (canFollowLog)
				{
					for (const GeometryChange& change : meshes.m_GeometryChanges)
					{
						if (change.m_Version <= renderer.m_GeometryVersion)
						{
							continue;
						}

						if (vertexGrowth != core::BufferGrowth::RECREATED &&
							change.m_Vertices.m_Count > 0)
						{
							isGeometryUploaded &= UploadToBuffer
							(
								device,
								renderer.m_Vertices,
								change.m_Vertices.m_First * static_cast<u32>(sizeof(Vertex)),
								meshes.m_Vertices.data() + change.m_Vertices.m_First,
								change.m_Vertices.m_Count * static_cast<u32>(sizeof(Vertex))
							);
						}

						if (indexGrowth != core::BufferGrowth::RECREATED &&
							change.m_Indices.m_Count > 0)
						{
							isGeometryUploaded &= UploadToBuffer
							(
								device,
								renderer.m_Indices,
								change.m_Indices.m_First * static_cast<u32>(sizeof(u32)),
								meshes.m_Indices.data() + change.m_Indices.m_First,
								change.m_Indices.m_Count * static_cast<u32>(sizeof(u32))
							);
						}
					}
				}

				if (!isGeometryUploaded)
				{
					// A ring recycle failed part way: the buffers are partly stale. The version stays behind, and from scratch
					// (the log cannot say which copies landed when a buffer was just recreated), so the next frame uploads whole.
					renderer.m_GeometryVersion = NO_GEOMETRY_VERSION;

					return AbandonFrame(device);
				}

				renderer.m_GeometryVersion = meshes.m_GeometryVersion;
			}

			if (renderer.m_MaterialVersion != materials.m_Version)
			{
				PackMaterialsGpu(materials, renderer.m_MaterialStaging);
				const u64 bytes =
					static_cast<u64>(renderer.m_MaterialStaging.size()) * sizeof(MaterialGpu);

				const core::BufferGrowth growth = GrowBuffer
				(
					device,
					renderer.m_Materials,
					renderer.m_MaterialBytes,
					bytes,
					BUFFER_USAGE_STORAGE_READ,
					"Materials"
				);

				if (growth == core::BufferGrowth::FAILED)
				{
					return AbandonFrame(device);
				}

				if (!UploadToBuffer
					(
						device,
						renderer.m_Materials,
						0,
						renderer.m_MaterialStaging.data(),
						static_cast<u32>(bytes)
					))
				{
					// the version stays: the whole table uploads again next frame
					return AbandonFrame(device);
				}

				renderer.m_MaterialVersion = materials.m_Version;
			}

			const u32 rowCount = InstanceRowCount(instances);
			const u32 recordBytes = static_cast<u32>
			(
				usesPackedInstances ? sizeof(InstancePackedGpu) : sizeof(InstanceGpu)
			);

			const u64 needBytes = static_cast<u64>(rowCount) * recordBytes;
			const core::BufferGrowth instanceGrowth = GrowBuffer
			(
				device,
				renderer.m_Instances,
				renderer.m_InstanceCapacityBytes,
				needBytes,
				BUFFER_USAGE_STORAGE_READ,
				"Instances"
			);

			if (instanceGrowth == core::BufferGrowth::FAILED)
			{
				return AbandonFrame(device);
			}

			// A renderer that never read this table (or read another one) has no version to compare: it uploads every row. So does
			// a switch between the 64-byte and the packed record: every row the buffer holds has the other layout.
			const bool recreated = instanceGrowth == core::BufferGrowth::RECREATED ||
				renderer.m_AreInstancesStale ||
				IsNewDirtyRowsReader(instances.m_DirtyRows, renderer.m_InstanceReader) ||
				renderer.m_AreInstancesPacked != usesPackedInstances;
			renderer.m_AreInstancesStale = false;
			renderer.m_AreInstancesPacked = usesPackedInstances;
			if (recreated)
			{
				// a new buffer holds nothing: upload every row
				renderer.m_RowRanges.assign(1, { .m_First = 0, .m_Count = rowCount });
			}
			else
			{
				CollectDirtyRanges
				(
					instances.m_DirtyRows,
					renderer.m_InstanceReader,
					rowCount,
					renderer.m_RowRanges
				);
			}

			for (const RowRange& range : renderer.m_RowRanges)
			{
				// Pack straight into the upload ring, in pieces that fit it.
				const u32 pieceRows = UPLOAD_RING_BYTES / recordBytes / 2;
				for (u32 done = 0; done < range.m_Count; done += pieceRows)
				{
					const RowRange piece =
					{ .m_First = range.m_First + done,
											 .m_Count = std::min(pieceRows, range.m_Count - done) };

					void* target = BeginUploadToBuffer
					(
						device,
						renderer.m_Instances,
						piece.m_First * recordBytes,
						piece.m_Count * recordBytes
					);

					if (target == nullptr)
					{
						// The ring could not be recycled (device lost, submit failed): nothing to write into. The dirty rows stay
						// dirty, and the buffer may hold only part of the rows, so the next frame uploads every row.
						renderer.m_AreInstancesStale = true;

						return AbandonFrame(device);
					}

					if (usesPackedInstances)
					{
						PackInstancesPackedGpu
						(
							instances,
							piece,
							static_cast<InstancePackedGpu*>(target)
						);
					}
					else
					{
						PackInstancesGpu(instances, piece, static_cast<InstanceGpu*>(target));
					}
				}

				dirtyRows += range.m_Count;
			}

			if (usesGpuCulling)
			{
				// the level of detail is chosen for this target
				renderer.m_GpuCuller.m_ViewportHeight = renderer.m_Height;
				const bool areCullTablesUploaded = UploadCullTables
				(
					renderer.m_GpuCuller,
					meshes,
					instances,
					recreated || renderer.m_IsGpuCullerStale,
					renderer.m_RowRanges,
					usesOcclusion
				);

				if (!areCullTablesUploaded)
				{
					// upload every row once a buffer can be grown again
					renderer.m_IsGpuCullerStale = true;

					return AbandonFrame(device);
				}
			}

			// a CPU frame leaves the culler behind
			renderer.m_IsGpuCullerStale = !usesGpuCulling ? renderer.m_IsGpuCullingReady : false;
			// This renderer's copy is current; other renderers mirroring the same table still see these changes.
			MarkDirtyRowsSeen(instances.m_DirtyRows, renderer.m_InstanceReader);
		}

		// --- the per-draw instance row list (CPU path). Its contents come from the Forward pass's prepare job, so the buffer is sized
		// here for the worst case (every row visible): the graph imports the handle before the job has run. The GPU path culls in
		// compute passes after the uploads.
		if (!usesGpuCulling)
		{
			const core::BufferGrowth growth = GrowBuffer
			(
				device,
				renderer.m_InstanceRows,
				renderer.m_InstanceRowsCapacity,
				static_cast<u64>(InstanceRowCount(instances)) * sizeof(u32),
				BUFFER_USAGE_VERTEX,
				"InstanceRows"
			);

			if (growth == core::BufferGrowth::FAILED)
			{
				return AbandonFrame(device);
			}
		}

		const FrameConstants frameConstants = MakeFrameConstants(view);
		const bool usesBindless = !usesEnvironment &&
			!core::IsNullHandle(renderer.m_BindlessPipeline) &&
			core::IsNullHandle(renderer.m_MaterialBinding.m_Pipeline);

		if (usesBindless)
		{
			if (!UploadToBuffer
				(
					device,
					renderer.m_FrameData,
					0,
					&frameConstants,
					sizeof frameConstants
				))
			{
				return AbandonFrame(device);
			}
		}

		if (usesGpuCulling)
		{
			// the culling passes add their recording time
			stats.m_CullMs = stats.m_CpuMs = stats.m_SortMs = stats.m_StreamMs = 0.0f;
		}

		stats.m_DirtyRowsUploaded = dirtyRows;
		// the Uploads pass adds the row list
		stats.m_UploadMs = static_cast<f32>((GetTimeInSeconds() - syncStart) * 1000.0);

		// --- the frame as a graph. Buffers are imported (their GPU objects outlive the frame); the passes are:
		//       Uploads (transfer)                 the table copies recorded above, flushed
		//       Particles (compute)                optional GPU particle simulation
		//       GPU culling, one of
		//         Cull (compute)                   frustum only: reset, count, offsets, scatter
		//         CullPhase1 -> Forward ->         what was drawn last frame, drawn first (depth and colour cleared)
		//         HizLevel0..n (compute) ->        the depth pyramid, one level per pass
		//         CullPhase2 -> UpdateHistory ->   the rest tested against the pyramid; the history for the next frame
		//         ForwardPhase2                    loads colour and depth, draws what phase 2 found
		//     (CPU culling has just the Forward pass)
		//     then a Readback pass when the caller wants the pixels. A depth nobody samples is DONT_CARE as store op: on a tile GPU it
		//     never leaves tile memory; with occlusion it is stored once, because the pyramid reads it.
		FrameGraph& graph = renderer.m_FrameGraph;
		ResetFrameGraph(graph);
		const auto importBuffer = [&](const char* name, BufferHandle handle, bool hasContent
								  ) -> FrameGraphBuffer
		{
			const BufferResource* resource = core::FindHandlePoolItem(device.m_Buffers, handle);
			if (resource == nullptr)
			{
				return {};
			}

			return ImportBuffer
			(
				graph,
				{ .m_DebugName = name, .m_Size = resource->m_Size },
				hasContent,
				PackBufferHandle(handle)
			);
		};

		const FrameGraphBuffer instancesBuffer =
			importBuffer("Instances", renderer.m_Instances, true);

		const FrameGraphBuffer materialsBuffer =
			importBuffer("Materials", renderer.m_Materials, true);

		const FrameGraphBuffer verticesBuffer = importBuffer("Vertices", renderer.m_Vertices, true);
		const FrameGraphBuffer indicesBuffer = importBuffer("Indices", renderer.m_Indices, true);
		const FrameGraphBuffer frameDataBuffer = usesBindless
			? importBuffer("FrameConstants", renderer.m_FrameData, true)
			: FrameGraphBuffer{};

		FrameGraphBuffer instanceRowsBuffer;
		FrameGraphBuffer cullRecordsBuffer;
		FrameGraphBuffer meshRecordsBuffer;
		FrameGraphBuffer historyBuffer;
		FrameGraphBuffer bucketPositionsBuffer;
		struct OutputBuffers
		{
			FrameGraphBuffer m_State;
			FrameGraphBuffer m_VisibleRows;
			FrameGraphBuffer m_DrawArguments;
		};
		OutputBuffers outputBuffers[CULL_OUTPUT_SET_COUNT];
		if (usesGpuCulling)
		{
			const GpuCuller& culler = renderer.m_GpuCuller;
			cullRecordsBuffer = importBuffer("CullRecords", culler.m_CullRecords, true);
			meshRecordsBuffer = importBuffer("CullMeshes", culler.m_MeshRecords, true);
			historyBuffer = importBuffer("CullHistory", culler.m_History, true);
			bucketPositionsBuffer =
				importBuffer("CullBucketPositions", culler.m_BucketPositions, false);

			for (u32 set = 0; set < (usesOcclusion ? CULL_OUTPUT_SET_COUNT : 1u); ++set)
			{
				const char* const suffix = set == 0 ? "" : "Phase2";
				char name[48];
				std::snprintf(name, sizeof name, "CullState%s", suffix);
				outputBuffers[set].m_State =
					importBuffer(name, culler.m_Outputs[set].m_State, false);

				std::snprintf(name, sizeof name, "CullVisible%s", suffix);
				outputBuffers[set].m_VisibleRows =
					importBuffer(name, culler.m_Outputs[set].m_VisibleRows, false);

				std::snprintf(name, sizeof name, "CullArgs%s", suffix);
				outputBuffers[set].m_DrawArguments =
					importBuffer(name, culler.m_Outputs[set].m_DrawArguments, false);
			}
		}
		else
		{
			instanceRowsBuffer = importBuffer("InstanceRows", renderer.m_InstanceRows, true);
		}

		const auto readIf = [](FrameGraphPassBuilder& builder, FrameGraphBuffer buffer)
		{
			if (IsValid(buffer))
			{
				ReadBuffer(builder, buffer);
			}
		};

		const auto writeIf = [](FrameGraphPassBuilder& builder, FrameGraphBuffer buffer)
		{
			if (IsValid(buffer))
			{
				WriteBuffer(builder, buffer);
			}
		};

		AddPass
		(
			graph,
			"Uploads",
			[&](FrameGraphPassBuilder& builder)
			{
				SetPassType(builder, FrameGraphPassType::TRANSFER);
				for (const FrameGraphBuffer target : { instancesBuffer,
													   materialsBuffer,
													   verticesBuffer,
													   indicesBuffer,
													   instanceRowsBuffer,
													   cullRecordsBuffer,
													   meshRecordsBuffer,
													   historyBuffer,
													   frameDataBuffer })
				{
					writeIf(builder, target);
				}
			},
			[&](const FrameGraphPassContext&)
			{
				// Device thread, after the prepare jobs: the row list the Forward prepare built goes into the upload ring here.
				const f64 rowUploadStart = GetTimeInSeconds();
				const u32 rowBytes = usesGpuCulling
					? 0u
					: static_cast<u32>(renderer.m_DrawStream.m_InstanceRows.size() * sizeof(u32));

				if (rowBytes != 0)
				{
					// Inside the graph, too late to abandon the frame: the row list is rebuilt every frame, so a failed upload costs
					// this frame's draws only.
					if (!UploadToBuffer
						(
							device,
							renderer.m_InstanceRows,
							0,
							renderer.m_DrawStream.m_InstanceRows.data(),
							rowBytes
						))
					{
						CORE_LOG_ERROR
						(
							"RenderScene: the instance row list could not be uploaded, this frame draws stale rows"
						);
					}
				}

				stats.m_UploadMs +=
					static_cast<f32>((GetTimeInSeconds() - rowUploadStart) * 1000.0);

				stats.m_BytesUploaded =
					static_cast<u32>(std::min<u64>(device.m_BytesUploadedThisFrame, 0xffffffffu));

				// the tables must be on the GPU before the passes below read them
				FlushUploads(device);
			}
		);

		// The particle system owns these buffers. The graph knows them so that it orders the simulation's writes before the
		// forward pass's draw reads them. The quad indices are not listed: their upload brings its own barriers.
		FrameGraphBuffer particlesBuffer;
		FrameGraphBuffer particleIndicesBuffer;
		FrameGraphBuffer particleCounterBuffer;
		FrameGraphBuffer particleArgumentsBuffer;
		if (renderer.m_Particles != nullptr)
		{
			const ParticleSystem& particles = *renderer.m_Particles;
			particlesBuffer = importBuffer("Particles", particles.m_Particles, true);
			particleIndicesBuffer = importBuffer("ParticlesAlive", particles.m_LiveIndices, true);
			particleCounterBuffer = importBuffer("ParticlesCounter", particles.m_Counter, true);
			particleArgumentsBuffer =
				importBuffer("ParticlesArgs", particles.m_DrawArguments, true);

			AddPass
			(
				graph,
				"Particles",
				[&](FrameGraphPassBuilder& builder)
				{
					SetPassType(builder, FrameGraphPassType::COMPUTE);
					for (const FrameGraphBuffer output : { particlesBuffer,
														   particleIndicesBuffer,
														   particleCounterBuffer,
														   particleArgumentsBuffer })
					{
						writeIf(builder, output);
					}

					// the counter is read back even when no pass draws the particles
					MarkSideEffect(builder);
				},
				[&](const FrameGraphPassContext&)
				{
					// Simulate, live list, draw arguments; the draw is inside a forward pass below.
					RecordParticles(*renderer.m_Particles, view.m_ParticleTimeStep, true);
				}
			);
		}

		const FrameGraphTexture target = ImportTexture
		(
			graph,
			{ .m_DebugName = "Preview",
			  .m_Width = renderer.m_Width,
			  .m_Height = renderer.m_Height,
			  .m_Format = TextureFormat::RGBA8 },
			false,
			PackTextureHandle(renderer.m_ColorTarget)
		);

		MarkOutput(graph, target);
		FrameGraphTexture depth;

		// The forward body: binds the tables and draws, from the CPU stream or from one phase's indirect draws.
		const auto recordForward =
			[&](const GpuCullOutputs* gpuOutputs, bool isFirst, bool drawsParticles)
		{
			PROFILE_ZONE("render::ForwardPass");
			// Behind everything, so only in the pass that clears the target; a later phase draws over it.
			if (usesEnvironment && isFirst)
			{
				RecordEnvironmentSky(renderer, view);
			}

			const bool hasMaterialBinding =
				!core::IsNullHandle(renderer.m_MaterialBinding.m_Pipeline);

			const FrameConstants& constants = frameConstants;
			if (usesBindless)
			{
				// Bindless: one pipeline bind binds the heap; the tables are named by heap index or buffer address.
				BindGraphicsPipeline(device, renderer.m_BindlessPipeline);
				BindlessPushConstants push;
				if (renderer.m_UsesBufferAddresses)
				{
					push.m_Instances = GetBufferAddress(device, renderer.m_Instances);
					push.m_Materials = GetBufferAddress(device, renderer.m_Materials);
					push.m_Frame = GetBufferAddress(device, renderer.m_FrameData);
				}

				push.m_InstanceBuffer = GetBindlessIndex(device, renderer.m_Instances);
				push.m_MaterialBuffer = GetBindlessIndex(device, renderer.m_Materials);
				push.m_FrameBuffer = GetBindlessIndex(device, renderer.m_FrameData);
				push.m_MaterialCount =
					static_cast<u32>(std::max<size_t>(renderer.m_MaterialStaging.size(), 1));

				PushConstants(device, &push, sizeof push);
			}
			else
			{
				GraphicsPipelineHandle fixedPipeline =
					usesPackedInstances ? renderer.m_PackedPipeline : renderer.m_Pipeline;
				if (usesEnvironment)
				{
					fixedPipeline = renderer.m_Environment.m_SurfacePipeline;
				}

				BindGraphicsPipeline
				(
					device,
					hasMaterialBinding ? renderer.m_MaterialBinding.m_Pipeline : fixedPipeline
				);

				PushVertexUniforms(device, 0, &constants, sizeof constants);
			}

			if (hasMaterialBinding)
			{
				// Compiled material: slot 0 = its parameter block (the contract of Source/Material), slot 1 = frame constants.
				PushFragmentUniforms
				(
					device,
					0,
					renderer.m_MaterialBinding.m_Parameters,
					renderer.m_MaterialBinding.m_ParameterBytes
				);

				PushFragmentUniforms(device, 1, &constants, sizeof constants);
				BindFragmentTextures
				(
					device,
					0,
					renderer.m_MaterialBinding.m_Textures,
					MATERIAL_TEXTURE_SLOT_COUNT
				);
			}
			else if (usesEnvironment)
			{
				BindEnvironmentSurface(renderer, view);
			}
			else if (!usesBindless)
			{
				PushFragmentUniforms(device, 0, &constants, sizeof constants);
			}

			if (!usesBindless)
			{
				BindVertexStorageBuffers(device, 0, &renderer.m_Instances, 1);
			}

			if (!hasMaterialBinding && !usesBindless && !usesEnvironment)
			{
				BindFragmentStorageBuffers(device, 0, &renderer.m_Materials, 1);
			}

			const BufferHandle vertexBuffers[2] =
			{
				renderer.m_Vertices,
				gpuOutputs != nullptr ? gpuOutputs->m_VisibleRows : renderer.m_InstanceRows,
			};

			BindVertexBuffers(device, 0, vertexBuffers, 2);
			// The scene tables' shared index buffer is 32-bit: one indirect draw list spans all its meshes.
			BindIndexBuffer(device, renderer.m_Indices, IndexType::UINT32);
			if (gpuOutputs != nullptr)
			{
				// One indexed indirect draw per non-empty mesh slot; with the indirect-count tier the GPU-written count bounds the
				// draws, otherwise every slot is drawn (empty ones carry zero instances).
				// bounded by the device's limit on draws per indirect call
				DrawIndexedIndirectCount
				(
					device,
					gpuOutputs->m_DrawArguments,
					0,
					gpuOutputs->m_State,
					GpuCullDrawCountOffset(renderer.m_GpuCuller),
					std::min
					(
						renderer.m_GpuCuller.m_BucketCount,
						device.m_Capabilities.m_MaxDrawIndirectCount
					)
				);
			}
			else
			{
				GpuDrawSink sink = { .m_Device = &device, .m_Meshes = &meshes };
				RunDrawList(renderer.m_DrawStream, sink);
			}

			if (drawsParticles && renderer.m_Particles != nullptr)
			{
				DrawParticles
				(
					*renderer.m_Particles,
					device,
					view.m_ViewProjection,
					view.m_CameraRight,
					view.m_CameraUp
				);
			}
		};

		// `phaseSet` -1 = the CPU stream, otherwise the output set of the GPU culling phase this pass draws.
		const auto addForwardPass =
			[&](const char* name, bool isFirst, i32 phaseSet, bool drawsParticles)
		{
			// CPU path: cull, sort and stream are this pass's prepare job; it writes the scratch, the stream and these stats, which
			// only this pass's recording reads. A GPU phase has nothing to prepare (its cull is a compute pass).
			AddPass
			(
				graph,
				name,
				[&](FrameGraphPassBuilder& builder)
				{
					FrameGraphAttachmentDesc colorAttachment =
					{ .m_KeepsContents = !isFirst,
																 .m_HasClear = isFirst };

					for (u32 c = 0; c < 4; ++c)
					{
						colorAttachment.m_ClearValue.m_Value[c] = view.m_ClearColor[c];
					}

					WriteColorAttachment(builder, target, colorAttachment);
					if (isFirst)
					{
						depth = CreateTransientTexture
						(
							builder,
							{ .m_DebugName = "Depth",
							  .m_Width = renderer.m_Width,
							  .m_Height = renderer.m_Height,
							  .m_Format = TextureFormat::D32F }
						);
					}

					FrameGraphAttachmentDesc depthAttachment =
					{ .m_KeepsContents = !isFirst,
																 .m_HasClear = isFirst };

					depthAttachment.m_ClearValue.m_Value[0] = 1.0f;
					WriteDepthAttachment(builder, depth, depthAttachment);
					for (const FrameGraphBuffer input : { instancesBuffer,
														  materialsBuffer,
														  verticesBuffer,
														  indicesBuffer,
														  frameDataBuffer })
					{
						readIf(builder, input);
					}

					if (drawsParticles)
					{
						for (const FrameGraphBuffer input :
							 { particlesBuffer, particleIndicesBuffer, particleArgumentsBuffer })
						{
							readIf(builder, input);
						}
					}

					if (phaseSet >= 0)
					{
						readIf(builder, outputBuffers[phaseSet].m_VisibleRows);
						readIf(builder, outputBuffers[phaseSet].m_DrawArguments);
					}
					else
					{
						readIf(builder, instanceRowsBuffer);
						SetPassPrepare
						(
							builder,
							[&]()
							{
								PrepareDrawStreamSystem
								(
									renderer.m_Context,
									instances,
									materials,
									cullView,
									renderer.m_Scratch,
									renderer.m_DrawStream,
									stats
								);

								stats.m_TrianglesSubmitted =
									CountStreamTriangles(renderer.m_DrawStream, meshes);
							}
						);
					}
				},
				[&, isFirst, phaseSet, drawsParticles](const FrameGraphPassContext&)
				{
					const GpuCullOutputs* outputs =
						phaseSet >= 0 ? &renderer.m_GpuCuller.m_Outputs[phaseSet] : nullptr;
					recordForward(outputs, isFirst, drawsParticles);
				}
			);
		};

		FrameGraphTexture hizLevels[HIZ_MAX_LEVELS];
		const auto recordCull = [&](GpuCullPhase phase, const GpuCullPyramid* levels)
		{
			const f64 cullStart = GetTimeInSeconds();
			RecordGpuCullPhase(renderer.m_GpuCuller, cullView, phase, levels);
			// recording the compute passes
			stats.m_CullMs += static_cast<f32>((GetTimeInSeconds() - cullStart) * 1000.0);
			stats.m_CpuMs = stats.m_CullMs;
		};

		// The pyramid of this frame as the culling kernels bind it (the levels are pool textures, resolved at execution).
		const auto resolvePyramid = [&](const FrameGraphPassContext& context)
		{
			GpuCullPyramid resolved;
			resolved.m_LevelCount = HizLevelCount
			(
				renderer.m_Width,
				renderer.m_Height,
				renderer.m_Occlusion.m_MaxPyramidLevels
			);

			resolved.m_DepthWidth = renderer.m_Width;
			resolved.m_DepthHeight = renderer.m_Height;
			resolved.m_DepthBias = renderer.m_Occlusion.m_DepthBias;
			for (u32 level = 0; level < resolved.m_LevelCount; ++level)
			{
				resolved.m_Levels[level] = ResolveGraphTexture(context, hizLevels[level]);
			}

			return resolved;
		};

		if (!usesGpuCulling)
		{
			addForwardPass("Forward", true, -1, true);
		}
		else if (!usesOcclusion)
		{
			AddPass
			(
				graph,
				"Cull",
				[&](FrameGraphPassBuilder& builder)
				{
					SetPassType(builder, FrameGraphPassType::COMPUTE);
					ReadBuffer(builder, cullRecordsBuffer);
					ReadBuffer(builder, meshRecordsBuffer);
					WriteBuffer(builder, bucketPositionsBuffer);
					WriteBuffer(builder, outputBuffers[0].m_State);
					WriteBuffer(builder, outputBuffers[0].m_VisibleRows);
					WriteBuffer(builder, outputBuffers[0].m_DrawArguments);
				},
				[&](const FrameGraphPassContext&)
				{
					recordCull(GpuCullPhase::FRUSTUM_ONLY, nullptr);
				}
			);

			addForwardPass("Forward", true, 0, true);
		}
		else
		{
			AddPass
			(
				graph,
				"CullPhase1",
				[&](FrameGraphPassBuilder& builder)
				{
					SetPassType(builder, FrameGraphPassType::COMPUTE);
					ReadBuffer(builder, cullRecordsBuffer);
					ReadBuffer(builder, meshRecordsBuffer);
					ReadBuffer(builder, historyBuffer);
					WriteBuffer(builder, bucketPositionsBuffer);
					WriteBuffer(builder, outputBuffers[0].m_State);
					WriteBuffer(builder, outputBuffers[0].m_VisibleRows);
					WriteBuffer(builder, outputBuffers[0].m_DrawArguments);
				},
				[&](const FrameGraphPassContext&)
				{
					recordCull(GpuCullPhase::OCCLUSION_PHASE_1, nullptr);
				}
			);

			addForwardPass("Forward", true, 0, false);
			const u32 levelCount = HizLevelCount
			(
				renderer.m_Width,
				renderer.m_Height,
				renderer.m_Occlusion.m_MaxPyramidLevels
			);

			for (u32 level = 0; level < levelCount; ++level)
			{
				char name[32];
				std::snprintf(name, sizeof name, "HizLevel%u", level);
				AddPass
				(
					graph,
					name,
					[&, level, levelName = std::string(name)](FrameGraphPassBuilder& builder)
					{
						SetPassType(builder, FrameGraphPassType::COMPUTE);
						SampleTexture(builder, level == 0 ? depth : hizLevels[level - 1]);
						hizLevels[level] = CreateTransientTexture
						(
							builder,
							{ .m_DebugName = levelName.c_str(),
							  .m_Width = HizLevelExtent(renderer.m_Width, level),
							  .m_Height = HizLevelExtent(renderer.m_Height, level),
							  .m_Format = TextureFormat::R32F }
						);

						WriteStorageTexture(builder, hizLevels[level]);
					},
					[&, level](const FrameGraphPassContext& context)
					{
						const f64 start = GetTimeInSeconds();
						RecordHizLevel
						(
							renderer.m_GpuCuller,
							ResolveGraphTexture(context, level == 0 ? depth : hizLevels[level - 1]),
							level == 0 ? renderer.m_Width
									   : HizLevelExtent(renderer.m_Width, level - 1),
							level == 0 ? renderer.m_Height
									   : HizLevelExtent(renderer.m_Height, level - 1),
							ResolveGraphTexture(context, hizLevels[level]),
							HizLevelExtent(renderer.m_Width, level),
							HizLevelExtent(renderer.m_Height, level)
						);

						stats.m_CullMs += static_cast<f32>((GetTimeInSeconds() - start) * 1000.0);
						stats.m_CpuMs = stats.m_CullMs;
					}
				);
			}

			AddPass
			(
				graph,
				"CullPhase2",
				[&](FrameGraphPassBuilder& builder)
				{
					SetPassType(builder, FrameGraphPassType::COMPUTE);
					ReadBuffer(builder, cullRecordsBuffer);
					ReadBuffer(builder, meshRecordsBuffer);
					ReadBuffer(builder, historyBuffer);
					for (u32 level = 0; level < levelCount; ++level)
					{
						SampleTexture(builder, hizLevels[level]);
					}

					WriteBuffer(builder, bucketPositionsBuffer);
					WriteBuffer(builder, outputBuffers[1].m_State);
					WriteBuffer(builder, outputBuffers[1].m_VisibleRows);
					WriteBuffer(builder, outputBuffers[1].m_DrawArguments);
				},
				[&](const FrameGraphPassContext& context)
				{
					const GpuCullPyramid resolved = resolvePyramid(context);
					recordCull(GpuCullPhase::OCCLUSION_PHASE_2, &resolved);
				}
			);

			AddPass
			(
				graph,
				"UpdateHistory",
				[&](FrameGraphPassBuilder& builder)
				{
					SetPassType(builder, FrameGraphPassType::COMPUTE);
					ReadBuffer(builder, cullRecordsBuffer);
					for (u32 level = 0; level < levelCount; ++level)
					{
						SampleTexture(builder, hizLevels[level]);
					}

					WriteBuffer(builder, historyBuffer);
					// the frustum / not-occluded counters
					WriteBuffer(builder, outputBuffers[1].m_State);
				},
				[&](const FrameGraphPassContext& context)
				{
					const GpuCullPyramid resolved = resolvePyramid(context);
					const f64 start = GetTimeInSeconds();
					RecordGpuCullHistory(renderer.m_GpuCuller, cullView, resolved);
					stats.m_CullMs += static_cast<f32>((GetTimeInSeconds() - start) * 1000.0);
					stats.m_CpuMs = stats.m_CullMs;
				}
			);

			addForwardPass("ForwardPhase2", false, 1, true);
		}

		if (readback != nullptr)
		{
			AddPass
			(
				graph,
				"Readback",
				[&](FrameGraphPassBuilder& builder)
				{
					ReadbackTexture(builder, target);
				},
				[](const FrameGraphPassContext&)
				{
				}
			);
		}

		FrameGraphExecuteResult executed;
		if (CompileFrameGraph(graph, renderer.m_FrameGraphPool))
		{
			executed = ExecuteFrameGraph
			(
				graph,
				renderer.m_FrameGraphPool,
				renderer.m_FrameGraphGpuPool,
				device,
				renderer.m_Context
			);

			renderer.m_LastPreparedPassCount = executed.m_PreparedPassCount;
			TrimGpuPool(renderer.m_FrameGraphPool, renderer.m_FrameGraphGpuPool, device);
		}
		else
		{
			CORE_LOG_ERROR("render: frame graph invalid: %s", DescribeFrameGraph(graph).c_str());
		}

		const u32 stateBytes =
			GpuCullStateExtraWord(renderer.m_GpuCuller.m_BucketCount, CULL_STATE_EXTRA_WORDS) *
			static_cast<u32>(sizeof(u32));

		if (usesGpuCulling)
		{
			// The counters come back with the frame (a few hundred bytes) for the statistics.
			QueueBufferReadback
			(
				device,
				renderer.m_GpuCuller.m_Outputs[0].m_State,
				stateBytes,
				&renderer.m_StateReadback
			);

			if (usesOcclusion)
			{
				QueueBufferReadback
				(
					device,
					renderer.m_GpuCuller.m_Outputs[1].m_State,
					stateBytes,
					&renderer.m_SecondStateReadback
				);
			}
		}

		stats.m_RenderPasses = graph.m_Stats.m_RenderPassCount;
		stats.m_ComputePasses = graph.m_Stats.m_ComputePassCount;
		stats.m_AttachmentBytes = graph.m_Stats.m_AttachmentBytes;
		const bool isSubmitted = EndFrame(device, executed.m_ReadbackTexture, readback);
		CopyFrameDataStats(device, stats);
		if (renderer.m_Particles != nullptr)
		{
			NoteParticleFrameEnd(*renderer.m_Particles, isSubmitted);
		}

		const bool ok = isSubmitted && executed.m_Ok;
		if (usesGpuCulling && renderer.m_StateReadback.size() >= stateBytes)
		{
			// The counters of this frame (EndFrame has waited for the GPU): drawn instances, draw calls and triangles over the phases.
			const u32 slots = renderer.m_GpuCuller.m_MeshSlotCount;
			const u32 buckets = renderer.m_GpuCuller.m_BucketCount;
			stats.m_InstancesTotal = LiveInstanceCount(instances);
			stats.m_InstancesVisible = 0;
			stats.m_InstancesOccluded = 0;
			stats.m_DrawCalls = 0;
			stats.m_TrianglesSubmitted = 0;
			const std::vector<u8>* readbacks[CULL_OUTPUT_SET_COUNT] =
			{
				&renderer.m_StateReadback,
				&renderer.m_SecondStateReadback,
			};

			for (u32 set = 0; set < (usesOcclusion ? CULL_OUTPUT_SET_COUNT : 1u); ++set)
			{
				if (readbacks[set]->size() < stateBytes)
				{
					continue;
				}

				const u32* state = reinterpret_cast<const u32*>(readbacks[set]->data());
				stats.m_InstancesVisible += state[GpuCullStateExtraWord(buckets, CULL_STATE_TOTAL)];
				// a bucket is (level, mesh slot): level * slots + slot
				for (u32 bucket = 0; bucket < buckets && slots > 0; ++bucket)
				{
					stats.m_DrawCalls += state[bucket] != 0 ? 1u : 0u;
					stats.m_TrianglesSubmitted += static_cast<u64>
												  (
													  MeshLodIndexCount
													  (
														  meshes.m_Pool.m_Items[bucket % slots],
														  bucket / slots
													  ) /
													  3
												  ) *
						state[bucket];
				}

				if (set == 1)
				{
					stats.m_InstancesOccluded =
						state[GpuCullStateExtraWord(buckets, CULL_STATE_FRUSTUM_COUNT)] -
						state[GpuCullStateExtraWord(buckets, CULL_STATE_NOT_OCCLUDED_COUNT)];
				}
			}
		}

		stats.m_GpuTimestampMs = static_cast<f32>(device.m_LastFrameGpuMilliseconds);
		// wall time of the whole frame incl. the GPU wait
		stats.m_GpuMs = static_cast<f32>((GetTimeInSeconds() - frameStart) * 1000.0);

		return ok;
	}
} // namespace render
