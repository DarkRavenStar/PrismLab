// Source/Render/Renderer.cpp
// The forward renderer (SDL GPU and Vulkan backends), with CPU or GPU culling.

#include "Renderer.h"

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdio>
#include <cstring>
#include <iterator>
#include <string>

#include "SDL3/SDL.h"

#include "BufferGrowth.h"
#include "ParticleSystem.h"
#include "ShaderBlobs.h"
#include "Shaders/BindlessTableLayout.hlsli"
#include "Vulkan/VulkanDevice.h"

#include "Core/Assert.h"
#include "Core/Log.h"
#include "Profile/Profile.h"

namespace
{

	// Frame graph names of the Hi-Z passes and levels (literals: the graph keeps the pointers for the frame).
	const char* const HIZ_PASS_NAMES[] = { "HizPass0", "HizPass1", "HizPass2" };
	static_assert(std::size(HIZ_PASS_NAMES) == render::HizPassCount(render::HIZ_MAX_LEVELS));
	const char* const HIZ_LEVEL_NAMES[render::HIZ_MAX_LEVELS] =
	{
		"HizLevel0",
		"HizLevel1",
		"HizLevel2",
		"HizLevel3",
		"HizLevel4",
		"HizLevel5",
		"HizLevel6",
		"HizLevel7",
		"HizLevel8",
		"HizLevel9",
		"HizLevel10",
		"HizLevel11",
	};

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

	// What the bindless pipelines read as the frame buffer: the frame constants, then the environment's (zeros without one).
	struct BindlessFrameConstants
	{
		FrameConstants m_Frame;
		render::BindlessEnvironmentConstants m_Environment;
	};

	// ForwardBindless.hlsl reads the three tables as raw bytes at the offsets of BindlessTableLayout.hlsli.
	static_assert(sizeof(render::InstanceGPU) == BINDLESS_INSTANCE_BYTES);
	static_assert(offsetof(render::InstanceGPU, m_Row0) == BINDLESS_INSTANCE_ROW0_OFFSET);
	static_assert(offsetof(render::InstanceGPU, m_Row1) == BINDLESS_INSTANCE_ROW1_OFFSET);
	static_assert(offsetof(render::InstanceGPU, m_Row2) == BINDLESS_INSTANCE_ROW2_OFFSET);
	static_assert(offsetof(render::InstanceGPU, m_Material) == BINDLESS_INSTANCE_MATERIAL_OFFSET);
	static_assert(sizeof(render::MaterialGPU) == BINDLESS_MATERIAL_BYTES);
	static_assert(offsetof(render::MaterialGPU, m_BaseColorMetallic) == BINDLESS_MATERIAL_BASE_COLOR_METALLIC_OFFSET);
	static_assert(offsetof(render::MaterialGPU, m_RoughnessOcclusionStrength) == BINDLESS_MATERIAL_ROUGHNESS_OFFSET);
	static_assert(offsetof(render::MaterialGPU, m_EmissiveNormalScale) == BINDLESS_MATERIAL_EMISSIVE_NORMAL_SCALE_OFFSET);
	static_assert(offsetof(render::MaterialGPU, m_TextureIndices) == BINDLESS_MATERIAL_TEXTURE_INDICES_OFFSET);
	static_assert(offsetof(render::MaterialGPU, m_EmissiveTexturePadding) == BINDLESS_MATERIAL_EMISSIVE_TEXTURE_OFFSET);
	static_assert(sizeof(FrameConstants) == BINDLESS_FRAME_BYTES);
	static_assert(offsetof(FrameConstants, m_ViewProjection) == BINDLESS_FRAME_VIEW_PROJECTION_OFFSET);
	static_assert(sizeof(core::Mat4) == 4 * BINDLESS_MATRIX_ROW_BYTES);
	static_assert(offsetof(FrameConstants, m_CameraPosition) == BINDLESS_FRAME_CAMERA_POSITION_OFFSET);
	static_assert(offsetof(FrameConstants, m_LightDirection) == BINDLESS_FRAME_LIGHT_DIRECTION_OFFSET);
	static_assert(offsetof(FrameConstants, m_LightColor) == BINDLESS_FRAME_LIGHT_COLOR_OFFSET);
	static_assert(offsetof(FrameConstants, m_AmbientColor) == BINDLESS_FRAME_AMBIENT_COLOR_OFFSET);
	static_assert(offsetof(BindlessFrameConstants, m_Environment) == BINDLESS_ENVIRONMENT_OFFSET);
	static_assert(sizeof(render::BindlessEnvironmentConstants) == BINDLESS_ENVIRONMENT_BYTES);
	static_assert(
		offsetof(render::BindlessEnvironmentConstants, m_ExposureAndSpecularMip) ==
		BINDLESS_ENVIRONMENT_PARAMETERS_OFFSET - BINDLESS_ENVIRONMENT_OFFSET
	);
	static_assert(render::SH_COEFFICIENT_COUNT == BINDLESS_ENVIRONMENT_SH_COUNT);

	constexpr u32 VERTEX_STRIDE = sizeof(render::Vertex);
	constexpr u32 INSTANCE_ROW_STRIDE = sizeof(u32);

	void CopyToFloat4(f32 (&out)[4], core::Vec3 v, f32 w = 0.0f)
	{
		out[0] = v.x;
		out[1] = v.y;
		out[2] = v.z;
		out[3] = w;
	}

	FrameConstants MakeFrameConstants(const render::ViewParameters& view)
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
		// heap indices of the environment's specular cube and BRDF table (ForwardEnvironmentBindless.hlsl); unused without one
		u32 m_SpecularCube = 0;
		u32 m_BrdfTable = 0;
		// The frame's view-projection, the same 16 floats as FrameConstants::m_ViewProjection (rows in the order the frame table
		// stores them). In push constants the vertex shader reads it once per draw: Arm GPUs promote push constants and uniform
		// buffers into registers, while storage loads from the frame table run on every vertex (Arm GPU Best Practices
		// Developer Guide, 10.8 "Uniforms").
		f32 m_ViewProjection[16] = {};
	};

	// 112 bytes: within render::PUSH_CONSTANT_BYTES (128, the minimum every Vulkan device guarantees)
	static_assert(sizeof(BindlessPushConstants) == 112);
	static_assert(sizeof(BindlessPushConstants) <= render::PUSH_CONSTANT_BYTES);
	static_assert(offsetof(BindlessPushConstants, m_ViewProjection) == 48, "BindlessCommon.hlsli: after the six heap indices");
	static_assert(sizeof(core::Mat4) == sizeof(BindlessPushConstants::m_ViewProjection));

	// The bindless forward pipeline without the tangent (vertex layout of MakeForwardPipelineDesc: no attribute 4). Optional:
	// when its blobs are missing, m_BindlessPipeline draws every frame.
	void CreateBindlessNoTangentPipeline(render::Renderer& renderer, const render::ShaderBlobs& blobs, bool usesAddresses)
	{
		render::Device& device = *renderer.m_Device;
		const std::vector<u8>& vertex =
			usesAddresses ? blobs.m_BindlessAddressNoTangentVertexSpirv
			: blobs.m_BindlessHeapNoTangentVertexSpirv;
		const std::vector<u8>& fragment =
			usesAddresses ? blobs.m_BindlessAddressNoTangentFragmentSpirv
			: blobs.m_BindlessHeapNoTangentFragmentSpirv;

		const bool hasVertexBlob = !vertex.empty();
		const bool hasFragmentBlob = !fragment.empty();
		const bool hasBlobs = hasVertexBlob && hasFragmentBlob;

		if (!hasBlobs)
		{
			CORE_LOG_WARNING("render: tangent-less bindless shaders not found; every frame draws with the tangent");

			return;
		}

		render::ShaderDesc vertexDesc;
		vertexDesc.m_DebugName = "ForwardBindlessNoTangent.VS";
		vertexDesc.m_Stage = render::ShaderStage::VERTEX;
		vertexDesc.m_EntryPoint = usesAddresses ? "VSBindlessAddressNoTangent" : "VSBindlessHeapNoTangent";
		vertexDesc.m_Spirv = vertex.data();
		vertexDesc.m_SpirvSize = static_cast<u32>(vertex.size());
		renderer.m_BindlessNoTangentVertexShader = CreateShader(device, vertexDesc);

		render::ShaderDesc fragmentDesc;
		fragmentDesc.m_DebugName = "ForwardBindlessNoTangent.PS";
		fragmentDesc.m_Stage = render::ShaderStage::FRAGMENT;
		fragmentDesc.m_EntryPoint = usesAddresses ? "PSBindlessAddressNoTangent" : "PSBindlessHeapNoTangent";
		fragmentDesc.m_Spirv = fragment.data();
		fragmentDesc.m_SpirvSize = static_cast<u32>(fragment.size());
		renderer.m_BindlessNoTangentFragmentShader = CreateShader(device, fragmentDesc);

		render::GraphicsPipelineDesc pipeline = render::MakeBindlessNoTangentPipelineDesc
		(
			renderer.m_BindlessNoTangentVertexShader,
			renderer.m_BindlessNoTangentFragmentShader
		);

		pipeline.m_DebugName = usesAddresses ? "ForwardBindlessAddressNoTangent" : "ForwardBindlessHeapNoTangent";
		pipeline.m_DepthFormat = render::ChooseSceneDepthFormat(device.m_Capabilities);
		pipeline.m_SampleCount = renderer.m_SampleCount;
		renderer.m_BindlessNoTangentPipeline = render::CreateGraphicsPipeline(device, pipeline);

		if (core::IsNullHandle(renderer.m_BindlessNoTangentPipeline))
		{
			CORE_LOG_WARNING("render: tangent-less bindless pipeline not created; every frame draws with the tangent");
		}
	}

	// Creates the bindless forward pipeline when the device has the tier and the blobs exist; the compat pipeline stays the
	// fallback. Not an error when it is unavailable.
	void CreateBindlessPipeline(render::Renderer& renderer, const render::ShaderBlobs& blobs)
	{
		render::Device& device = *renderer.m_Device;

		if (!render::HasTier(device.m_Capabilities, render::DEVICE_TIER_BINDLESS))
		{
			return;
		}

		const bool usesAddresses = render::HasTier(device.m_Capabilities, render::DEVICE_TIER_BUFFER_ADDRESS);
		const std::vector<u8>& vertex = usesAddresses ? blobs.m_BindlessAddressVertexSpirv
			: blobs.m_BindlessHeapVertexSpirv;
		const std::vector<u8>& fragment =
			usesAddresses ? blobs.m_BindlessAddressFragmentSpirv
			: blobs.m_BindlessHeapFragmentSpirv;

		const bool isVertexEmpty = vertex.empty();
		const bool isFragmentEmpty = fragment.empty();

		if (isVertexEmpty || isFragmentEmpty)
		{
			CORE_LOG_WARNING("render: bindless forward shaders not found; the compat pipeline is used");

			return;
		}

		renderer.m_BindlessVertexShader = CreateShader
		(
			device,
			{ .m_DebugName = "ForwardBindless.VS",
			  .m_Stage = render::ShaderStage::VERTEX,
			  .m_EntryPoint = usesAddresses ? "VSBindlessAddress" : "VSBindlessHeap",
			  .m_Spirv = vertex.data(),
			  .m_SpirvSize = static_cast<u32>(vertex.size()) }
		);

		renderer.m_BindlessFragmentShader = CreateShader
		(
			device,
			{ .m_DebugName = "ForwardBindless.PS",
			  .m_Stage = render::ShaderStage::FRAGMENT,
			  .m_EntryPoint = usesAddresses ? "PSBindlessAddress" : "PSBindlessHeap",
			  .m_Spirv = fragment.data(),
			  .m_SpirvSize = static_cast<u32>(fragment.size()) }
		);

		render::GraphicsPipelineDesc pipeline =
			render::MakeBindlessForwardPipelineDesc(renderer.m_BindlessVertexShader, renderer.m_BindlessFragmentShader);

		pipeline.m_DebugName = usesAddresses ? "ForwardBindlessAddress" : "ForwardBindlessHeap";
		pipeline.m_DepthFormat = render::ChooseSceneDepthFormat(device.m_Capabilities);
		pipeline.m_SampleCount = renderer.m_SampleCount;
		renderer.m_BindlessPipeline = render::CreateGraphicsPipeline(device, pipeline);
		CreateBindlessNoTangentPipeline(renderer, blobs, usesAddresses);
		renderer.m_FrameData = CreateBuffer
		(
			device,
			{
				.m_DebugName = "FrameConstants",
				.m_Size = sizeof(BindlessFrameConstants),
				.m_Usage = render::BUFFER_USAGE_STORAGE_READ,
			}
		);

		renderer.m_UsesBufferAddresses = usesAddresses;
	}

	// The copies of a frame that was not submitted never ran, while the versions below say that they did: the next frame uploads
	// every table whole.
	void ForgetUploadedTables(render::Renderer& renderer)
	{
		renderer.m_GeometryVersion = render::NO_GEOMETRY_VERSION;
		renderer.m_MaterialVersion = render::NO_MATERIAL_VERSION;
		renderer.m_AreInstancesStale = true;
		renderer.m_IsGpuCullerStale = true;
		renderer.m_GpuCuller.m_MeshTableId = 0; // no table has this id
	}

	// A table could not be uploaded (its buffer could not be grown, already logged): the frame is submitted without drawing, so
	// the device is ready for the next one, and RenderScene reports failure.
	bool AbandonFrame(render::Renderer& renderer)
	{
		if (!EndFrame(*renderer.m_Device, {}, nullptr))
		{
			ForgetUploadedTables(renderer);
		}

		return false;
	}

	// Receives the decoded draw stream and records the draws.
	struct GPUDrawSink
	{
		render::Device* m_Device = nullptr;
		const render::MeshTable* m_Meshes = nullptr;
		const render::MeshRecord* m_Mesh = nullptr;
		u32 m_Lod = 0; // level of detail of m_Mesh (Cull.h EncodeMeshLOD)

		void SetPipeline(u32) {} // one pipeline; the pipeline switch is a no-op

		void SetMesh(u32 argument)
		{
			m_Mesh = &m_Meshes->m_Pool.m_Items[render::MeshOfDrawArgument(argument)];
			m_Lod = render::LODOfDrawArgument(argument);
		}

		void Draw(u32 firstInstance, u32 instanceCount)
		{
			render::DrawIndexed
			(
				*m_Device,
				render::MeshLODIndexCount(*m_Mesh, m_Lod),
				instanceCount,
				render::MeshLODFirstIndex(*m_Mesh, m_Lod),
				m_Mesh->m_BaseVertex,
				firstInstance
			);
		}
	};

	render::TextureHandle CreatePreviewColorTarget(render::Device& device, u32 width, u32 height)
	{
		return CreateTexture
		(
			device,
			{
				.m_DebugName = "PreviewColor",
				.m_Width = width,
				.m_Height = height,
				.m_Format = render::TextureFormat::RGBA8,
			}
		);
	}

	// The frame graph handles of one culling phase's output buffers.
	struct OutputBuffers
	{
		render::FrameGraphBuffer m_State;
		render::FrameGraphBuffer m_VisibleRows;
		render::FrameGraphBuffer m_DrawArguments;
	};

	// What the steps of one RenderScene frame share: the inputs, the path choices of this frame, the constants and the frame graph
	// handles. It lives on RenderScene's stack for the whole frame, so the pass callbacks keep a reference to it.
	struct SceneFrame
	{
		SceneFrame(
			render::Renderer& renderer,
			const render::MeshTable& meshes,
			const render::MaterialTable& materials,
			render::InstanceTable& instances,
			const render::CullView& cullView,
			const render::ViewParameters& view,
			render::FrameStats& stats
		)
			: m_Renderer(renderer)
			, m_Device(*renderer.m_Device)
			, m_Meshes(meshes)
			, m_Materials(materials)
			, m_Instances(instances)
			, m_CullView(cullView)
			, m_CpuCullView(cullView)
			, m_View(view)
			, m_Stats(stats)
			, m_Graph(renderer.m_FrameGraph)
		{
		}

		render::Renderer& m_Renderer;
		render::Device& m_Device;
		const render::MeshTable& m_Meshes;
		const render::MaterialTable& m_Materials;
		render::InstanceTable& m_Instances;
		const render::CullView& m_CullView;
		// the CPU path's view: m_CullView plus the level-of-detail inputs (ChooseFramePath)
		render::CullView m_CpuCullView;
		const render::ViewParameters& m_View;
		render::FrameStats& m_Stats;
		render::FrameGraph& m_Graph;

		bool m_UsesGpuCulling = false;
		bool m_UsesOcclusion = false;
		bool m_UsesEnvironment = false;
		bool m_UsesPackedInstances = false;
		bool m_UsesBindless = false;
		// the bindless pipeline draws the environment's surfaces (with textures); implies m_UsesBindless and m_UsesEnvironment
		bool m_UsesBindlessEnvironment = false;
		FrameConstants m_FrameConstants = {};

		render::FrameGraphBuffer m_InstancesBuffer;
		render::FrameGraphBuffer m_MaterialsBuffer;
		render::FrameGraphBuffer m_VerticesBuffer;
		render::FrameGraphBuffer m_IndicesBuffer;
		render::FrameGraphBuffer m_FrameDataBuffer;
		render::FrameGraphBuffer m_InstanceRowsBuffer;
		render::FrameGraphBuffer m_CullRecordsBuffer;
		render::FrameGraphBuffer m_MeshRecordsBuffer;
		render::FrameGraphBuffer m_HistoryBuffer;
		render::FrameGraphBuffer m_BucketPositionsBuffer;
		OutputBuffers m_OutputBuffers[render::CULL_OUTPUT_SET_COUNT];
		render::FrameGraphBuffer m_ParticlesBuffer;
		render::FrameGraphBuffer m_ParticleIndicesBuffer;
		render::FrameGraphBuffer m_ParticleCounterBuffer;
		render::FrameGraphBuffer m_ParticleArgumentsBuffer;
		render::FrameGraphTexture m_Target;
		// Above one sample: the multisampled colour the forward passes draw into, resolved into m_Target (invalid otherwise)
		render::FrameGraphTexture m_MultisampleColor;
		render::FrameGraphTexture m_Depth; // as many samples as the forward passes
		// Multisampled with occlusion only: the first forward pass's depth resolved with MAX into one sample (invalid otherwise)
		render::FrameGraphTexture m_ResolvedDepth;
		render::FrameGraphTexture m_HizLevels[render::HIZ_MAX_LEVELS];
	};

	// Whether Hi-Z occlusion may run at the renderer's sample count.
	//
	// Why it matters:
	//   - The pyramid's first level is built from the forward pass's depth.
	//   - It must hold the farthest depth of every sample it covers, or it culls what shows through a sample.
	//
	// One sample:
	//   - The depth itself.
	//
	// More samples:
	//   - The first forward pass resolves its depth with MAX into a single-sample depth, and the Hi-Z build samples that.
	//     Our depth is forward Z, so MAX is the farthest sample.
	//   - MAX is optional in VK_KHR_depth_stencil_resolve (core in 1.2), hence Capabilities::m_SupportsDepthResolveMax.
	//   - Only SAMPLE_ZERO is required there. Sample 0 may hold a nearer surface than the others, so it is never used here.
	//
	// Where, with more samples, the view culls by the frustum alone:
	//   - On SDL GPU: it can neither sample a multisampled texture nor resolve a depth target (SDL_gpu.c refuses both).
	//   - On some devices, which lack MAX.
	//
	// The Hi-Z build is the renderer's only reader of depth, so no pass ever samples the multisampled depth.
	bool AllowsOcclusion(SceneFrame& frame)
	{
		render::Renderer& renderer = frame.m_Renderer;

		if (renderer.m_SampleCount == render::SINGLE_SAMPLE || frame.m_Device.m_Capabilities.m_SupportsDepthResolveMax)
		{
			return true;
		}

		if (!renderer.m_HasReportedOcclusionSampleCount)
		{
			constexpr const char* MESSAGE = "render: occlusion at %u samples needs a MAX depth resolve: frustum only";
			CORE_LOG_WARNING(MESSAGE, renderer.m_SampleCount);
			renderer.m_HasReportedOcclusionSampleCount = true;
		}

		return false;
	}

	// Chooses the culling path and the instance record of this frame.
	void ChooseFramePath(SceneFrame& frame)
	{
		render::Renderer& renderer = frame.m_Renderer;
		const u32 instanceRowCount = render::InstanceRowCount(frame.m_Instances);

		// The culling path of this frame: GPU when asked for (and available), or when AUTO and the scene is big enough.
		// AUTO's threshold is the measured crossover (Docs/Benchmarks/Render.md); the CPU (DOD) path wins below it on desktop.
		// AUTO keeps the GPU path a little below it (GPU_CULL_STAY_MIN_INSTANCES), so a scene near the line does not flip.
		// More rows than one dispatch covers (MAX_CULL_ROWS) take the CPU path whatever was asked for.
		const bool shouldAutoUseGPU = render::ShouldAutoUseGPUCulling(instanceRowCount, renderer.m_DidLastFrameUseGpuCulling);
		const bool autoUsesGpu = renderer.m_CullMode == render::CullMode::AUTO && shouldAutoUseGPU;

		frame.m_UsesGpuCulling = renderer.m_IsGpuCullingReady && instanceRowCount <= render::MAX_CULL_ROWS &&
			(renderer.m_CullMode == render::CullMode::GPU || autoUsesGpu);

		renderer.m_DidLastFrameUseGpuCulling = frame.m_UsesGpuCulling;

		frame.m_UsesOcclusion = frame.m_UsesGpuCulling && renderer.m_Occlusion.m_IsEnabled && AllowsOcclusion(frame);
		// The CPU path's view: the caller's plus the level-of-detail inputs (the same projection scale as GPUCuller.cpp).
		frame.m_CpuCullView.m_Meshes = &frame.m_Meshes;
		frame.m_CpuCullView.m_LodMaxErrorPixels = renderer.m_CpuLodMaxErrorPixels;
		const f32* row = frame.m_CullView.m_ViewProjection.m_Values + 4;
		const f32 projectionScale = std::sqrt(row[0] * row[0] + row[1] * row[1] + row[2] * row[2]);

		frame.m_CpuCullView.m_PixelsPerWorldUnit = projectionScale * static_cast<f32>(renderer.m_Height) * 0.5f;
		// A compiled material brings its own lighting; otherwise an attached environment replaces the directional light.
		frame.m_UsesEnvironment = HasRendererEnvironment(renderer) && core::IsNullHandle(renderer.m_MaterialBinding.m_Pipeline);

		// The packed instance record only where the fixed-shader pipeline draws: the bindless pipeline, the environment's
		// pipeline and a compiled material read the 64-byte InstanceGPU.
		frame.m_UsesPackedInstances = renderer.m_UsesPackedInstances && !frame.m_UsesEnvironment &&
			!core::IsNullHandle(renderer.m_PackedPipeline) && core::IsNullHandle(renderer.m_BindlessPipeline) &&
			core::IsNullHandle(renderer.m_MaterialBinding.m_Pipeline);
	}

	// Copies the vertex and index rows written since the version the renderer holds (or both tables whole). False when a ring
	// recycle failed part way and the buffers are partly stale.
	bool UploadGeometryChanges(
		render::Device& device,
		render::Renderer& renderer,
		const render::MeshTable& meshes,
		core::BufferGrowth vertexGrowth,
		core::BufferGrowth indexGrowth
	)
	{
		CORE_ASSERT_MESSAGE
		(
			vertexGrowth != core::BufferGrowth::FAILED &&
				indexGrowth != core::BufferGrowth::FAILED,
			"a failed growth is handled before the upload"
		);

		const u64 vertexCount = meshes.m_Vertices.size();
		const u64 indexCount = meshes.m_Indices.size();

		// UploadToBuffer takes u32 byte sizes: a table above 4 GiB fails the upload instead of wrapping the size
		constexpr u64 MAX_UPLOAD_BYTES = 0xffffffffull;
		const bool isVertexTableTooLarge = vertexCount * sizeof(render::Vertex) > MAX_UPLOAD_BYTES;
		const bool isIndexTableTooLarge = indexCount * sizeof(u32) > MAX_UPLOAD_BYTES;

		if (isVertexTableTooLarge || isIndexTableTooLarge)
		{
			return false;
		}

		bool isGeometryUploaded = true;
		// Only the rows written since the version this renderer holds: streaming N meshes in uploads each once, not the whole
		// table N times, and a mesh that reuses a hole uploads just that hole. A recreated buffer holds nothing, and a
		// renderer that never uploaded or fell behind the table's change log has no list to follow: those upload whole.
		const bool canFollowLog = renderer.m_GeometryVersion != render::NO_GEOMETRY_VERSION &&
			renderer.m_GeometryVersion >= meshes.m_ChangeLogBaseVersion;

		if (vertexGrowth == core::BufferGrowth::RECREATED || !canFollowLog)
		{
			isGeometryUploaded &= render::UploadToBuffer
			(
				device,
				renderer.m_Vertices,
				0,
				meshes.m_Vertices.data(),
				static_cast<u32>(vertexCount * sizeof(render::Vertex))
			);
		}

		if (indexGrowth == core::BufferGrowth::RECREATED || !canFollowLog)
		{
			isGeometryUploaded &= render::UploadToBuffer
			(
				device,
				renderer.m_Indices,
				0,
				meshes.m_Indices.data(),
				static_cast<u32>(indexCount * sizeof(u32))
			);
		}

		if (!canFollowLog)
		{
			return isGeometryUploaded;
		}

		const bool shouldUploadVertexChanges = vertexGrowth != core::BufferGrowth::RECREATED;
		const bool shouldUploadIndexChanges = indexGrowth != core::BufferGrowth::RECREATED;

		for (const render::GeometryChange& change : meshes.m_GeometryChanges)
		{
			if (change.m_Version <= renderer.m_GeometryVersion)
			{
				continue;
			}

			if (shouldUploadVertexChanges && change.m_Vertices.m_Count > 0)
			{
				isGeometryUploaded &= render::UploadToBuffer
				(
					device,
					renderer.m_Vertices,
					change.m_Vertices.m_First * static_cast<u32>(sizeof(render::Vertex)),
					meshes.m_Vertices.data() + change.m_Vertices.m_First,
					change.m_Vertices.m_Count * static_cast<u32>(sizeof(render::Vertex))
				);
			}

			if (shouldUploadIndexChanges && change.m_Indices.m_Count > 0)
			{
				isGeometryUploaded &= render::UploadToBuffer
				(
					device,
					renderer.m_Indices,
					change.m_Indices.m_First * static_cast<u32>(sizeof(u32)),
					meshes.m_Indices.data() + change.m_Indices.m_First,
					change.m_Indices.m_Count * static_cast<u32>(sizeof(u32))
				);
			}
		}

		return isGeometryUploaded;
	}

	// Grows the vertex and index buffers and uploads what changed. False means the frame must be abandoned.
	bool SyncGeometry(render::Device& device, render::Renderer& renderer, const render::MeshTable& meshes)
	{
		if (renderer.m_GeometryVersion == meshes.m_GeometryVersion)
		{
			return true;
		}

		const u64 vertexCount = meshes.m_Vertices.size();
		const u64 indexCount = meshes.m_Indices.size();
		const core::BufferGrowth vertexGrowth = render::GrowBuffer
		(
			device,
			renderer.m_Vertices,
			renderer.m_VertexBytes,
			vertexCount * sizeof(render::Vertex),
			render::BUFFER_USAGE_VERTEX,
			"Vertices"
		);

		const core::BufferGrowth indexGrowth = vertexGrowth == core::BufferGrowth::FAILED
			? core::BufferGrowth::FAILED
																						  : render::GrowBuffer
																							(
																								device,
																								renderer.m_Indices,
																								renderer.m_IndexBytes,
																								indexCount * sizeof(u32),
																								render::BUFFER_USAGE_INDEX,
																								"Indices"
																							);

		if (vertexGrowth == core::BufferGrowth::FAILED ||
			indexGrowth == core::BufferGrowth::FAILED)
		{
			// One buffer may be new and empty already (vertices RECREATED, indices FAILED). Next frame it reads as KEPT,
			// and following the change log would upload only the tail into it: forget the version so it uploads whole.
			renderer.m_GeometryVersion = render::NO_GEOMETRY_VERSION;

			return false;
		}

		if (!UploadGeometryChanges(device, renderer, meshes, vertexGrowth, indexGrowth))
		{
			// A ring recycle failed part way: the buffers are partly stale. The version stays behind, and from scratch
			// (the log cannot say which copies landed when a buffer was just recreated), so the next frame uploads whole.
			renderer.m_GeometryVersion = render::NO_GEOMETRY_VERSION;

			return false;
		}

		renderer.m_GeometryVersion = meshes.m_GeometryVersion;

		return true;
	}

	// Packs and uploads the material table when its version changed. False means the frame must be abandoned.
	bool SyncMaterials(render::Device& device, render::Renderer& renderer, const render::MaterialTable& materials)
	{
		if (renderer.m_MaterialVersion == materials.m_Version)
		{
			return true;
		}

		PackMaterialsGPU(materials, renderer.m_MaterialStaging);
		const u64 bytes = static_cast<u64>(renderer.m_MaterialStaging.size()) * sizeof(render::MaterialGPU);

		const core::BufferGrowth growth = render::GrowBuffer
		(
			device,
			renderer.m_Materials,
			renderer.m_MaterialBytes,
			bytes,
			render::BUFFER_USAGE_STORAGE_READ,
			"Materials"
		);

		if (growth == core::BufferGrowth::FAILED)
		{
			return false;
		}

		if (!render::UploadToBuffer
			(
				device,
				renderer.m_Materials,
				0,
				renderer.m_MaterialStaging.data(),
				static_cast<u32>(bytes)
			))
		{
			// the version stays: the whole table uploads again next frame
			return false;
		}

		renderer.m_MaterialVersion = materials.m_Version;
		// with the version: a frame abandoned above keeps the flag of the table the GPU holds
		renderer.m_HasNormalMaps = render::AnyMaterialHasNormalMap(materials);

		return true;
	}

	// Packs one dirty row range into the upload ring in pieces that fit it. False when the ring cannot be recycled.
	bool UploadInstanceRange(SceneFrame& frame, const render::RowRange& range, u32 recordBytes)
	{
		render::Renderer& renderer = frame.m_Renderer;
		render::Device& device = frame.m_Device;
		render::InstanceTable& instances = frame.m_Instances;
		const u32 pieceRows = render::UPLOAD_RING_BYTES / recordBytes / 2;

		for (u32 done = 0; done < range.m_Count; done += pieceRows)
		{
			const render::RowRange piece =
			{
				.m_First = range.m_First + done,
				.m_Count = std::min(pieceRows, range.m_Count - done),
			};

			void* target =
				BeginUploadToBuffer(device, renderer.m_Instances, piece.m_First * recordBytes, piece.m_Count * recordBytes);

			if (target == nullptr)
			{
				// The ring could not be recycled (device lost, submit failed): nothing to write into. The dirty rows stay
				// dirty, and the buffer may hold only part of the rows, so the next frame uploads every row.
				renderer.m_AreInstancesStale = true;

				return false;
			}

			if (frame.m_UsesPackedInstances)
			{
				PackInstancesPackedGPU(instances, piece, static_cast<render::InstancePackedGPU*>(target));
			}
			else
			{
				PackInstancesGPU(instances, piece, static_cast<render::InstanceGPU*>(target));
			}
		}

		return true;
	}

	// Packs the rows of renderer.m_RowRanges straight into the upload ring. False means the frame must be abandoned.
	bool UploadInstanceRows(SceneFrame& frame, u32 recordBytes, u32& dirtyRows)
	{
		CORE_ASSERT_MESSAGE(recordBytes != 0, "a row has a record size");
		const render::Renderer& renderer = frame.m_Renderer;

		for (const render::RowRange& range : renderer.m_RowRanges)
		{
			if (!UploadInstanceRange(frame, range, recordBytes))
			{
				return false;
			}

			dirtyRows += range.m_Count;
		}

		return true;
	}

	// Grows the instance buffer, collects the rows to copy and uploads them. `recreated` tells whether every row was uploaded.
	// False means the frame must be abandoned.
	bool SyncInstances(SceneFrame& frame, u32& dirtyRows, bool& recreated)
	{
		render::Renderer& renderer = frame.m_Renderer;
		render::Device& device = frame.m_Device;
		render::InstanceTable& instances = frame.m_Instances;
		const bool usesPackedInstances = frame.m_UsesPackedInstances;
		const u32 rowCount = render::InstanceRowCount(instances);
		const u32 recordBytes =
			static_cast<u32>(usesPackedInstances ? sizeof(render::InstancePackedGPU) : sizeof(render::InstanceGPU));

		const u64 needBytes = static_cast<u64>(rowCount) * recordBytes;
		const core::BufferGrowth instanceGrowth = render::GrowBuffer
		(
			device,
			renderer.m_Instances,
			renderer.m_InstanceCapacityBytes,
			needBytes,
			render::BUFFER_USAGE_STORAGE_READ,
			"Instances"
		);

		if (instanceGrowth == core::BufferGrowth::FAILED)
		{
			return false;
		}

		// A renderer that never read this table (or read another one) has no version to compare: it uploads every row. So does
		// a switch between the 64-byte and the packed record: every row the buffer holds has the other layout.
		recreated = instanceGrowth == core::BufferGrowth::RECREATED || renderer.m_AreInstancesStale ||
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
			CollectDirtyRanges(instances.m_DirtyRows, renderer.m_InstanceReader, rowCount, renderer.m_RowRanges);
		}

		return UploadInstanceRows(frame, recordBytes, dirtyRows);
	}

	// Uploads the tables the GPU culler reads. False means the frame must be abandoned.
	bool UploadGPUCullerTables(SceneFrame& frame, bool recreated)
	{
		CORE_ASSERT_MESSAGE(frame.m_UsesGpuCulling, "only the GPU path has cull tables");
		render::Renderer& renderer = frame.m_Renderer;

		// the level of detail is chosen for this target
		renderer.m_GpuCuller.m_ViewportHeight = renderer.m_Height;
		const bool shouldUploadAllRows = recreated || renderer.m_IsGpuCullerStale;
		const bool areCullTablesUploaded = UploadCullTables
		(
			renderer.m_GpuCuller,
			frame.m_Meshes,
			frame.m_Instances,
			shouldUploadAllRows,
			renderer.m_RowRanges,
			frame.m_UsesOcclusion
		);

		if (!areCullTablesUploaded)
		{
			// upload every row once a buffer can be grown again
			renderer.m_IsGpuCullerStale = true;

			return false;
		}

		return true;
	}

	// --- sync the GPU mirror of the tables: only what changed
	//
	// Why:
	//   - The tables live in CPU memory: the source of truth, edited by the app. The GPU holds a copy.
	//
	// How it works:
	//   - A version number per table says "geometry/materials changed".
	//   - The versions of 256-row blocks say which instance rows changed since this renderer last copied them.
	//     That is RenderTables.h DirtyRows, read through this renderer's own DirtyRowsReader.
	//   - So a static scene uploads nothing.
	//   - A moving one uploads only the moved blocks, packed straight into the upload ring.
	//
	// False means the frame must be abandoned.
	bool SyncTables(SceneFrame& frame, u32& dirtyRows)
	{
		PROFILE_ZONE("render::SyncTables");
		render::Renderer& renderer = frame.m_Renderer;

		// Sizes in u64 and growth through GrowBuffer (BufferGrowth.h): a table whose buffer cannot be grown is not uploaded
		// (its version stays, so the next frame tries again) and the frame ends without drawing, instead of copying into a
		// buffer that does not exist.
		// Another table than the one copied last (a new scene): its versions mean nothing here, upload it whole.
		if (renderer.m_MeshTableId != frame.m_Meshes.m_TableId)
		{
			renderer.m_MeshTableId = frame.m_Meshes.m_TableId;
			renderer.m_GeometryVersion = render::NO_GEOMETRY_VERSION;
		}

		if (renderer.m_MaterialTableId != frame.m_Materials.m_TableId)
		{
			renderer.m_MaterialTableId = frame.m_Materials.m_TableId;
			renderer.m_MaterialVersion = render::NO_MATERIAL_VERSION;
		}

		const bool isGeometrySynced = SyncGeometry(frame.m_Device, renderer, frame.m_Meshes);

		if (!isGeometrySynced)
		{
			return false;
		}

		const bool isMaterialsSynced = SyncMaterials(frame.m_Device, renderer, frame.m_Materials);

		if (!isMaterialsSynced)
		{
			return false;
		}

		bool recreated = false;

		if (!SyncInstances(frame, dirtyRows, recreated))
		{
			return false;
		}

		if (frame.m_UsesGpuCulling)
		{
			const bool areCullTablesUploaded = UploadGPUCullerTables(frame, recreated);

			if (!areCullTablesUploaded)
			{
				return false;
			}
		}

		// a CPU frame leaves the culler behind
		renderer.m_IsGpuCullerStale = !frame.m_UsesGpuCulling ? renderer.m_IsGpuCullingReady : false;
		// This renderer's copy is current; other renderers mirroring the same table still see these changes.
		MarkDirtyRowsSeen(frame.m_Instances.m_DirtyRows, renderer.m_InstanceReader);

		return true;
	}

	// Sizes the per-draw instance row list and uploads the frame constants. False means the frame must be abandoned.
	bool PrepareDrawBuffers(SceneFrame& frame)
	{
		render::Renderer& renderer = frame.m_Renderer;
		render::Device& device = frame.m_Device;

		// --- the per-draw instance row list (CPU path). Its contents come from the Forward pass's prepare job, so the buffer is
		// sized here for the worst case (every row visible): the graph imports the handle before the job has run. The GPU path
		// culls in compute passes after the uploads.
		if (!frame.m_UsesGpuCulling)
		{
			const core::BufferGrowth growth = render::GrowBuffer
			(
				device,
				renderer.m_InstanceRows,
				renderer.m_InstanceRowsCapacity,
				static_cast<u64>(render::InstanceRowCount(frame.m_Instances)) * sizeof(u32),
				render::BUFFER_USAGE_VERTEX,
				"InstanceRows"
			);

			if (growth == core::BufferGrowth::FAILED)
			{
				return false;
			}
		}

		frame.m_FrameConstants = MakeFrameConstants(frame.m_View);
		// An environment draws bindless too when its textured surface pipeline exists; otherwise the fixed one, factors only.
		const bool hasBindlessEnvironment = render::HasBindlessEnvironment(renderer);
		const bool canDrawEnvironment = !frame.m_UsesEnvironment || hasBindlessEnvironment;
		const bool hasBindlessPipeline = !core::IsNullHandle(renderer.m_BindlessPipeline);
		const bool hasMaterialBinding = !core::IsNullHandle(renderer.m_MaterialBinding.m_Pipeline);
		frame.m_UsesBindless = canDrawEnvironment && hasBindlessPipeline && !hasMaterialBinding;
		frame.m_UsesBindlessEnvironment = frame.m_UsesBindless && frame.m_UsesEnvironment;

		if (frame.m_UsesBindless)
		{
			BindlessFrameConstants bindlessFrame =
			{
				.m_Frame = frame.m_FrameConstants,
				.m_Environment = {},
			};

			if (frame.m_UsesBindlessEnvironment)
			{
				bindlessFrame.m_Environment = render::MakeBindlessEnvironmentConstants(renderer);
			}

			if (!render::UploadToBuffer(device, renderer.m_FrameData, 0, &bindlessFrame, sizeof bindlessFrame))
			{
				return false;
			}
		}

		return true;
	}

	// Imports a device buffer into the frame graph; an invalid handle gives an invalid graph buffer.
	render::FrameGraphBuffer ImportFrameBuffer(
		SceneFrame& frame,
		const char* name,
		render::BufferHandle handle,
		bool hasContent
	)
	{
		const render::BufferResource* resource = core::FindHandlePoolItem(frame.m_Device.m_Buffers, handle);

		if (resource == nullptr)
		{
			return {};
		}

		return ImportBuffer
		(
			frame.m_Graph,
			{ .m_DebugName = name, .m_Size = resource->m_Size },
			hasContent,
			render::PackBufferHandle(handle)
		);
	}

	void ReadBufferIf(render::FrameGraphPassBuilder& builder, render::FrameGraphBuffer buffer)
	{
		if (IsValid(buffer))
		{
			ReadBuffer(builder, buffer);
		}
	}

	void WriteBufferIf(render::FrameGraphPassBuilder& builder, render::FrameGraphBuffer buffer)
	{
		if (IsValid(buffer))
		{
			WriteBuffer(builder, buffer);
		}
	}

	// Imports the buffers of the GPU culler: the shared ones and the output set of each phase.
	void ImportCullBuffers(SceneFrame& frame)
	{
		CORE_ASSERT_MESSAGE(frame.m_UsesGpuCulling, "only the GPU path has cull buffers");
		const render::GPUCuller& culler = frame.m_Renderer.m_GpuCuller;
		frame.m_CullRecordsBuffer = ImportFrameBuffer(frame, "CullRecords", culler.m_CullRecords, true);

		frame.m_MeshRecordsBuffer = ImportFrameBuffer(frame, "CullMeshes", culler.m_MeshRecords, true);

		frame.m_HistoryBuffer = ImportFrameBuffer(frame, "CullHistory", culler.m_History, true);
		frame.m_BucketPositionsBuffer = ImportFrameBuffer(frame, "CullBucketPositions", culler.m_BucketPositions, false);

		for (u32 set = 0; set < (frame.m_UsesOcclusion ? render::CULL_OUTPUT_SET_COUNT : 1u); ++set)
		{
			const char* const suffix = set == 0 ? "" : "Phase2";
			char name[48];
			std::snprintf(name, sizeof name, "CullState%s", suffix);
			frame.m_OutputBuffers[set].m_State = ImportFrameBuffer(frame, name, culler.m_Outputs[set].m_State, false);

			std::snprintf(name, sizeof name, "CullVisible%s", suffix);
			frame.m_OutputBuffers[set].m_VisibleRows =
				ImportFrameBuffer(frame, name, culler.m_Outputs[set].m_VisibleRows, false);

			std::snprintf(name, sizeof name, "CullArgs%s", suffix);
			frame.m_OutputBuffers[set].m_DrawArguments =
				ImportFrameBuffer(frame, name, culler.m_Outputs[set].m_DrawArguments, false);
		}
	}

	// Imports the tables, and the culler's buffers or the instance row list, into the frame graph.
	void ImportSceneBuffers(SceneFrame& frame)
	{
		render::Renderer& renderer = frame.m_Renderer;
		frame.m_InstancesBuffer = ImportFrameBuffer(frame, "Instances", renderer.m_Instances, true);

		frame.m_MaterialsBuffer = ImportFrameBuffer(frame, "Materials", renderer.m_Materials, true);

		frame.m_VerticesBuffer = ImportFrameBuffer(frame, "Vertices", renderer.m_Vertices, true);

		frame.m_IndicesBuffer = ImportFrameBuffer(frame, "Indices", renderer.m_Indices, true);
		frame.m_FrameDataBuffer = frame.m_UsesBindless
			? ImportFrameBuffer(frame, "FrameConstants", renderer.m_FrameData, true)
													   : render::FrameGraphBuffer{};

		if (frame.m_UsesGpuCulling)
		{
			ImportCullBuffers(frame);
		}
		else
		{
			frame.m_InstanceRowsBuffer = ImportFrameBuffer(frame, "InstanceRows", renderer.m_InstanceRows, true);
		}
	}

	// The transfer pass that flushes the uploads recorded so far; on the CPU path it first uploads the row list.
	void AddUploadsPass(SceneFrame& frame)
	{
		AddPass
		(
			frame.m_Graph,
			"Uploads",
			[&frame](render::FrameGraphPassBuilder& builder)
			{
				render::SetPassType(builder, render::FrameGraphPassType::TRANSFER);

				for (const render::FrameGraphBuffer target : { frame.m_InstancesBuffer,
															   frame.m_MaterialsBuffer,
															   frame.m_VerticesBuffer,
															   frame.m_IndicesBuffer,
															   frame.m_InstanceRowsBuffer,
															   frame.m_CullRecordsBuffer,
															   frame.m_MeshRecordsBuffer,
															   frame.m_HistoryBuffer,
															   frame.m_FrameDataBuffer })
				{
					WriteBufferIf(builder, target);
				}
			},
			[&frame](const render::FrameGraphPassContext&)
			{
				render::Renderer& renderer = frame.m_Renderer;
				render::Device& device = frame.m_Device;
				render::FrameStats& stats = frame.m_Stats;
				// Device thread, after the prepare jobs: the row list the Forward prepare built goes into the upload ring here.
				const f64 rowUploadStart = render::GetTimeInSeconds();
				const u32 rowBytes =
					frame.m_UsesGpuCulling
					? 0u
					: static_cast<u32>(renderer.m_DrawStream.m_InstanceRows.size() * sizeof(u32));

				if (rowBytes != 0)
				{
					// Inside the graph, too late to abandon the frame: the row list is rebuilt every frame, so a failed upload costs
					// this frame's draws only.
					if (!render::UploadToBuffer
						(
							device,
							renderer.m_InstanceRows,
							0,
							renderer.m_DrawStream.m_InstanceRows.data(),
							rowBytes
						))
					{
						CORE_LOG_ERROR("RenderScene: the instance row list could not be uploaded, this frame draws stale rows");
					}
				}

				stats.m_UploadMs += static_cast<f32>((render::GetTimeInSeconds() - rowUploadStart) * 1000.0);

				stats.m_BytesUploaded = static_cast<u32>(std::min<u64>(device.m_BytesUploadedThisFrame, 0xffffffffu));

				// the tables must be on the GPU before the passes below read them
				FlushUploads(device);
			}
		);
	}

	// The particle system owns these buffers. The graph knows them so that it orders the simulation's writes before the
	// forward pass's draw reads them. The quad indices are not listed: their upload brings its own barriers.
	void AddParticlesPass(SceneFrame& frame)
	{
		render::Renderer& renderer = frame.m_Renderer;

		if (renderer.m_Particles == nullptr)
		{
			return;
		}

		const render::ParticleSystem& particles = *renderer.m_Particles;
		frame.m_ParticlesBuffer = ImportFrameBuffer(frame, "Particles", particles.m_Particles, true);

		frame.m_ParticleIndicesBuffer = ImportFrameBuffer(frame, "ParticlesAlive", particles.m_LiveIndices, true);

		frame.m_ParticleCounterBuffer = ImportFrameBuffer(frame, "ParticlesCounter", particles.m_Counter, true);

		frame.m_ParticleArgumentsBuffer = ImportFrameBuffer(frame, "ParticlesArgs", particles.m_DrawArguments, true);

		AddPass
		(
			frame.m_Graph,
			"Particles",
			[&frame](render::FrameGraphPassBuilder& builder)
			{
				render::SetPassType(builder, render::FrameGraphPassType::COMPUTE);

				for (const render::FrameGraphBuffer output : { frame.m_ParticlesBuffer,
															   frame.m_ParticleIndicesBuffer,
															   frame.m_ParticleCounterBuffer,
															   frame.m_ParticleArgumentsBuffer })
				{
					WriteBufferIf(builder, output);
				}

				// the counter is read back even when no pass draws the particles
				MarkSideEffect(builder);
			},
			[&frame](const render::FrameGraphPassContext&)
			{
				// Simulate, live list, draw arguments; the draw is inside a forward pass below.
				RecordParticles(*frame.m_Renderer.m_Particles, frame.m_View.m_ParticleTimeStep, true);
			}
		);
	}

	// Binds the forward pipeline and pushes the frame constants (bindless: the locations of the tables).
	void BindForwardPipeline(SceneFrame& frame, bool hasMaterialBinding)
	{
		render::Renderer& renderer = frame.m_Renderer;
		render::Device& device = frame.m_Device;

		if (frame.m_UsesBindless)
		{
			// Bindless: one pipeline bind binds the heap; the tables are named by heap index or buffer address.
			const bool usesEnvironment = frame.m_UsesBindlessEnvironment;
			render::BindGraphicsPipeline(device, render::ChooseBindlessForwardPipeline(renderer, usesEnvironment));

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
			push.m_MaterialCount = static_cast<u32>(std::max<size_t>(renderer.m_MaterialStaging.size(), 1));

			if (frame.m_UsesBindlessEnvironment)
			{
				push.m_SpecularCube = GetBindlessIndex(device, renderer.m_Environment.m_Textures.m_SpecularCube);
				push.m_BrdfTable = GetBindlessIndex(device, renderer.m_Environment.m_Textures.m_BrdfLut);
			}

			std::memcpy(push.m_ViewProjection, &frame.m_FrameConstants.m_ViewProjection, sizeof push.m_ViewProjection);
			PushConstants(device, &push, sizeof push);
		}
		else
		{
			render::GraphicsPipelineHandle fixedPipeline =
				frame.m_UsesPackedInstances ? renderer.m_PackedPipeline : renderer.m_Pipeline;

			if (frame.m_UsesEnvironment)
			{
				fixedPipeline = renderer.m_Environment.m_SurfacePipeline;
			}

			render::BindGraphicsPipeline(device, hasMaterialBinding ? renderer.m_MaterialBinding.m_Pipeline : fixedPipeline);

			PushVertexUniforms(device, 0, &frame.m_FrameConstants, sizeof frame.m_FrameConstants);
		}
	}

	// Binds the fragment uniforms, textures and storage buffers of the forward draw.
	void BindForwardResources(SceneFrame& frame, bool hasMaterialBinding)
	{
		render::Renderer& renderer = frame.m_Renderer;
		render::Device& device = frame.m_Device;
		const FrameConstants& constants = frame.m_FrameConstants;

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
			BindFragmentTextures(device, 0, renderer.m_MaterialBinding.m_Textures, render::MATERIAL_TEXTURE_SLOT_COUNT);
		}
		else if (frame.m_UsesBindless)
		{
			// the tables and the environment's textures are named by the push constants
		}
		else if (frame.m_UsesEnvironment)
		{
			BindEnvironmentSurface(renderer, frame.m_View);
		}
		else
		{
			PushFragmentUniforms(device, 0, &constants, sizeof constants);
		}

		if (!frame.m_UsesBindless)
		{
			BindVertexStorageBuffers(device, 0, &renderer.m_Instances, 1);
		}

		if (!hasMaterialBinding && !frame.m_UsesBindless && !frame.m_UsesEnvironment)
		{
			BindFragmentStorageBuffers(device, 0, &renderer.m_Materials, 1);
		}
	}

	// Binds the vertex and index buffers and issues the draws, from one phase's indirect draws or from the CPU stream.
	void DrawForwardGeometry(SceneFrame& frame, const render::GPUCullOutputs* gpuOutputs, bool drawsParticles)
	{
		render::Renderer& renderer = frame.m_Renderer;
		render::Device& device = frame.m_Device;
		const render::ViewParameters& view = frame.m_View;
		const render::BufferHandle vertexBuffers[2] =
		{
			renderer.m_Vertices,
			gpuOutputs != nullptr ? gpuOutputs->m_VisibleRows : renderer.m_InstanceRows,
		};

		BindVertexBuffers(device, 0, vertexBuffers, 2);
		// The scene tables' shared index buffer is 32-bit: one indirect draw list spans all its meshes.
		render::BindIndexBuffer(device, renderer.m_Indices, render::IndexType::UINT32);

		if (gpuOutputs != nullptr)
		{
			// One indexed indirect draw per non-empty (level, mesh) bucket; with the indirect-count tier the GPU-written count
			// bounds the draws, otherwise every bucket that exists is drawn (empty ones carry zero instances).
			// The backend splits the draws into calls the device's limit allows.
			const u32 maxDrawCount = renderer.m_GpuCuller.m_DrawableBucketCount;
			render::DrawIndexedIndirectCount
			(
				device,
				gpuOutputs->m_DrawArguments,
				0,
				gpuOutputs->m_State,
				GPUCullDrawCountOffset(renderer.m_GpuCuller),
				maxDrawCount
			);
		}
		else
		{
			GPUDrawSink sink = { .m_Device = &device, .m_Meshes = &frame.m_Meshes };
			RunDrawList(renderer.m_DrawStream, sink);
		}

		// A particle pipeline made for another sample count cannot draw in this pass (CreateParticles' sampleCount).
		const bool hasMatchingParticles =
			renderer.m_Particles != nullptr && renderer.m_Particles->m_SampleCount == renderer.m_SampleCount;

		// maybe unused: the assert compiles to nothing in a release build
		[[maybe_unused]] constexpr const char* PARTICLES_MESSAGE = "particles are created with the renderer's sample count";
		CORE_ASSERT_MESSAGE(renderer.m_Particles == nullptr || hasMatchingParticles, PARTICLES_MESSAGE);

		if (drawsParticles && hasMatchingParticles)
		{
			DrawParticles(*renderer.m_Particles, device, view.m_ViewProjection, view.m_CameraRight, view.m_CameraUp);
		}
	}

	// The forward body: binds the tables and draws, from the CPU stream or from one phase's indirect draws.
	void RecordForwardPass(SceneFrame& frame, const render::GPUCullOutputs* gpuOutputs, bool isFirst, bool drawsParticles)
	{
		CORE_ASSERT_MESSAGE
		(
			(gpuOutputs != nullptr) == frame.m_UsesGpuCulling,
			"the GPU path draws from a phase's outputs, the CPU path from the stream"
		);

		PROFILE_ZONE("render::ForwardPass");

		// Behind everything, so only in the pass that clears the target; a later phase draws over it.
		if (frame.m_UsesEnvironment && isFirst)
		{
			RecordEnvironmentSky(frame.m_Renderer, frame.m_View);
		}

		const bool hasMaterialBinding = !core::IsNullHandle(frame.m_Renderer.m_MaterialBinding.m_Pipeline);

		BindForwardPipeline(frame, hasMaterialBinding);
		BindForwardResources(frame, hasMaterialBinding);
		DrawForwardGeometry(frame, gpuOutputs, drawsParticles);
	}

	// CPU path: cull, sort and stream are the Forward pass's prepare job; it writes the scratch, the stream and these stats, which
	// only this pass's recording reads.
	void PrepareCPUDrawStream(SceneFrame& frame)
	{
		render::Renderer& renderer = frame.m_Renderer;
		PrepareDrawStreamSystem
		(
			renderer.m_Context,
			frame.m_Instances,
			frame.m_Materials,
			frame.m_CpuCullView,
			renderer.m_Scratch,
			renderer.m_DrawStream,
			frame.m_Stats
		);

		frame.m_Stats.m_TrianglesSubmitted = CountStreamTriangles(renderer.m_DrawStream, frame.m_Meshes);
	}

	// The colour and depth of a forward pass (the first creates them, a later phase loads them).
	//
	// Samples:
	//   - With one sample it draws into the imported target.
	//   - With more it draws into a multisampled colour and depth of the frame graph.
	//   - The colour is then resolved into the target when the render pass ends.
	//
	// Without occlusion:
	//   - No pass samples either multisampled texture, so compile leaves both DONT_CARE.
	//   - With the transient tier a tile GPU keeps their samples in tile memory only.
	//   - That memory is lazily allocated (FrameGraphExecutor.h). Only the resolved picture is written to memory.
	//
	// With occlusion (AllowsOcclusion):
	//   - The second phase loads both multisampled textures, so they are stored.
	//   - The first phase also resolves its depth with MAX into a single-sample depth that the Hi-Z build samples.
	void DeclareForwardAttachments(SceneFrame& frame, render::FrameGraphPassBuilder& builder, bool isFirst)
	{
		const render::Renderer& renderer = frame.m_Renderer;
		const u32 samples = renderer.m_SampleCount;
		const bool isMultisampled = samples > render::SINGLE_SAMPLE;
		const bool resolvesDepth = isFirst && isMultisampled && frame.m_UsesOcclusion;

		if (isFirst && isMultisampled)
		{
			frame.m_MultisampleColor = CreateTransientTexture
			(
				builder,
				{
					.m_DebugName = "ColorMultisample",
					.m_Width = renderer.m_Width,
					.m_Height = renderer.m_Height,
					.m_Format = render::TextureFormat::RGBA8, // the format of the target it is resolved into
					.m_SampleCount = samples,
				}
			);
		}

		if (isFirst)
		{
			frame.m_Depth = CreateTransientTexture
			(
				builder,
				{
					.m_DebugName = "Depth",
					.m_Width = renderer.m_Width,
					.m_Height = renderer.m_Height,
					.m_Format = render::ChooseSceneDepthFormat(frame.m_Device.m_Capabilities),
					.m_SampleCount = samples,
				}
			);
		}

		render::FrameGraphAttachmentDesc colorAttachment = { .m_KeepsContents = !isFirst,
			.m_HasClear = isFirst };

		for (u32 c = 0; c < 4; ++c)
		{
			colorAttachment.m_ClearValue.m_Value[c] = frame.m_View.m_ClearColor[c];
		}

		colorAttachment.m_ResolveTarget = isMultisampled ? frame.m_Target : render::FrameGraphTexture{};
		render::WriteColorAttachment(builder, isMultisampled ? frame.m_MultisampleColor : frame.m_Target, colorAttachment);
		render::FrameGraphAttachmentDesc depthAttachment = { .m_KeepsContents = !isFirst,
			.m_HasClear = isFirst };

		depthAttachment.m_ClearValue.m_Value[0] = 1.0f;

		if (resolvesDepth)
		{
			frame.m_ResolvedDepth = CreateTransientTexture
			(
				builder,
				{
					.m_DebugName = "DepthResolved",
					.m_Width = renderer.m_Width,
					.m_Height = renderer.m_Height,
					.m_Format = render::ChooseSceneDepthFormat(frame.m_Device.m_Capabilities),
				}
			);

			depthAttachment.m_ResolveTarget = frame.m_ResolvedDepth;
			depthAttachment.m_ResolveMode = render::ResolveMode::MAX; // forward Z: the farthest sample, conservative
		}

		render::WriteDepthAttachment(builder, frame.m_Depth, depthAttachment);
	}

	// The depth the Hi-Z build reduces: the MAX-resolved depth under MSAA, otherwise the forward pass's own depth.
	render::FrameGraphTexture HizSourceDepth(const SceneFrame& frame)
	{
		return render::IsValid(frame.m_ResolvedDepth) ? frame.m_ResolvedDepth : frame.m_Depth;
	}

	// Declares the attachments and reads of a forward pass; `phaseSet` -1 = the CPU stream, otherwise the output set of the
	// GPU culling phase this pass draws.
	void DeclareForwardPass(
		SceneFrame& frame,
		render::FrameGraphPassBuilder& builder,
		bool isFirst,
		i32 phaseSet,
		bool drawsParticles
	)
	{
		CORE_ASSERT_MESSAGE
		(
			phaseSet < static_cast<i32>(render::CULL_OUTPUT_SET_COUNT),
			"a phase draws one of the cull output sets"
		);

		DeclareForwardAttachments(frame, builder, isFirst);

		for (const render::FrameGraphBuffer input : { frame.m_InstancesBuffer,
													  frame.m_MaterialsBuffer,
													  frame.m_VerticesBuffer,
													  frame.m_IndicesBuffer,
													  frame.m_FrameDataBuffer })
		{
			ReadBufferIf(builder, input);
		}

		if (drawsParticles)
		{
			for (const render::FrameGraphBuffer input :
				 { frame.m_ParticlesBuffer, frame.m_ParticleIndicesBuffer, frame.m_ParticleArgumentsBuffer })
			{
				ReadBufferIf(builder, input);
			}
		}

		if (phaseSet >= 0)
		{
			ReadBufferIf(builder, frame.m_OutputBuffers[phaseSet].m_VisibleRows);
			ReadBufferIf(builder, frame.m_OutputBuffers[phaseSet].m_DrawArguments);
			ReadBufferIf(builder, frame.m_OutputBuffers[phaseSet].m_State); // holds the draw count of the indirect draws
		}
		else
		{
			ReadBufferIf(builder, frame.m_InstanceRowsBuffer);
			SetPassPrepare
			(
				builder,
				[&frame]() { PrepareCPUDrawStream(frame); }
			);
		}
	}

	// `phaseSet` -1 = the CPU stream, otherwise the output set of the GPU culling phase this pass draws.
	void AddForwardPass(SceneFrame& frame, const char* name, bool isFirst, i32 phaseSet, bool drawsParticles)
	{
		AddPass
		(
			frame.m_Graph,
			name,
			[&](render::FrameGraphPassBuilder& builder)
			{
				DeclareForwardPass(frame, builder, isFirst, phaseSet, drawsParticles);
			},
			[&frame, isFirst, phaseSet, drawsParticles](const render::FrameGraphPassContext&)
			{
				const render::GPUCullOutputs* outputs =
					phaseSet >= 0 ? &frame.m_Renderer.m_GpuCuller.m_Outputs[phaseSet] : nullptr;
				RecordForwardPass(frame, outputs, isFirst, drawsParticles);
			}
		);
	}

	// Records one culling phase and adds its recording time to the stats.
	void RecordCull(SceneFrame& frame, render::GPUCullPhase phase, const render::GPUCullPyramid* levels)
	{
		const f64 cullStart = render::GetTimeInSeconds();
		render::RecordGPUCullPhase(frame.m_Renderer.m_GpuCuller, frame.m_CullView, phase, levels);
		// recording the compute passes
		frame.m_Stats.m_CullMs += static_cast<f32>((render::GetTimeInSeconds() - cullStart) * 1000.0);
		frame.m_Stats.m_CpuMs = frame.m_Stats.m_CullMs;
	}

	// The pyramid of this frame as the culling kernels bind it (the levels are pool textures, resolved at execution).
	render::GPUCullPyramid ResolvePyramid(const SceneFrame& frame, const render::FrameGraphPassContext& context)
	{
		const render::Renderer& renderer = frame.m_Renderer;
		render::GPUCullPyramid resolved;
		resolved.m_LevelCount =
			render::HizLevelCount(renderer.m_Width, renderer.m_Height, renderer.m_Occlusion.m_MaxPyramidLevels);

		CORE_ASSERT_MESSAGE(resolved.m_LevelCount <= render::HIZ_MAX_LEVELS, "the pyramid has at most HIZ_MAX_LEVELS levels");

		resolved.m_DepthWidth = renderer.m_Width;
		resolved.m_DepthHeight = renderer.m_Height;
		resolved.m_DepthBias = renderer.m_Occlusion.m_DepthBias;

		for (u32 level = 0; level < resolved.m_LevelCount; ++level)
		{
			resolved.m_Levels[level] = render::ResolveGraphTexture(context, frame.m_HizLevels[level]);
		}

		return resolved;
	}

	// The frustum-only GPU path: one culling pass, then the Forward pass that draws its output.
	void AddFrustumCullPasses(SceneFrame& frame)
	{
		CORE_ASSERT_MESSAGE
		(
			frame.m_UsesGpuCulling && !frame.m_UsesOcclusion,
			"the frustum-only path is the GPU path without occlusion"
		);

		AddPass
		(
			frame.m_Graph,
			"Cull",
			[&frame](render::FrameGraphPassBuilder& builder)
			{
				render::SetPassType(builder, render::FrameGraphPassType::COMPUTE);
				ReadBuffer(builder, frame.m_CullRecordsBuffer);
				ReadBuffer(builder, frame.m_MeshRecordsBuffer);
				WriteBuffer(builder, frame.m_BucketPositionsBuffer);
				WriteBuffer(builder, frame.m_OutputBuffers[0].m_State);
				WriteBuffer(builder, frame.m_OutputBuffers[0].m_VisibleRows);
				WriteBuffer(builder, frame.m_OutputBuffers[0].m_DrawArguments);
			},
			[&frame](const render::FrameGraphPassContext&)
			{
				RecordCull(frame, render::GPUCullPhase::FRUSTUM_ONLY, nullptr);
			}
		);

		AddForwardPass(frame, "Forward", true, 0, true);
	}

	// HIZ_LEVELS_PER_PASS levels of the depth pyramid (Hiz.hlsl CSBuildLevels): a compute pass that reduces the level below its
	// first (or the depth) into up to that many levels; 3 passes cover the 12 levels of a 4K depth buffer.
	void AddHizPass(SceneFrame& frame, u32 pass, u32 levelCount)
	{
		const u32 hizPassCount = render::HizPassCount(levelCount);
		CORE_ASSERT_MESSAGE
		(
			pass < hizPassCount && levelCount <= render::HIZ_MAX_LEVELS,
			"the pyramid has at most HIZ_MAX_LEVELS levels"
		);

		const u32 firstLevel = pass * render::HIZ_LEVELS_PER_PASS;
		const u32 passLevelCount = std::min(levelCount - firstLevel, render::HIZ_LEVELS_PER_PASS);
		AddPass
		(
			frame.m_Graph,
			HIZ_PASS_NAMES[pass],
			[&frame, firstLevel, passLevelCount](render::FrameGraphPassBuilder& builder)
			{
				render::SetPassType(builder, render::FrameGraphPassType::COMPUTE);
				SampleTexture(builder, firstLevel == 0 ? HizSourceDepth(frame) : frame.m_HizLevels[firstLevel - 1]);

				for (u32 level = firstLevel; level < firstLevel + passLevelCount; ++level)
				{
					frame.m_HizLevels[level] = CreateTransientTexture
					(
						builder,
						{
							.m_DebugName = HIZ_LEVEL_NAMES[level],
							.m_Width = render::HizLevelExtent(frame.m_Renderer.m_Width, level),
							.m_Height = render::HizLevelExtent(frame.m_Renderer.m_Height, level),
							.m_Format = render::TextureFormat::R32F,
							.m_IsComputeWritable = true, // the compute build writes it as a storage texture
						}
					);

					WriteStorageTexture(builder, frame.m_HizLevels[level]);
				}
			},
			[&frame, pass, firstLevel, passLevelCount, hizPassCount](const render::FrameGraphPassContext& context)
			{
				render::Renderer& renderer = frame.m_Renderer;
				const f64 start = render::GetTimeInSeconds();

				// One GPU time scope over the whole pyramid (timestamps tier): Device::m_LastFrameGpuTimings "HiZ".
				if (pass == 0)
				{
					render::BeginGPUTimer(frame.m_Device, render::HIZ_GPU_TIMER_NAME);
				}

				render::TextureHandle levels[render::HIZ_LEVELS_PER_PASS];

				for (u32 slot = 0; slot < passLevelCount; ++slot)
				{
					levels[slot] = render::ResolveGraphTexture(context, frame.m_HizLevels[firstLevel + slot]);
				}

				RecordHizPass
				(
					renderer.m_GpuCuller,
					render::ResolveGraphTexture
					(
						context,
						firstLevel == 0 ? HizSourceDepth(frame) : frame.m_HizLevels[firstLevel - 1]
					),
					renderer.m_Width,
					renderer.m_Height,
					firstLevel,
					levels,
					passLevelCount
				);

				if (pass + 1 == hizPassCount)
				{
					EndGPUTimer(frame.m_Device);
				}

				frame.m_Stats.m_CullMs += static_cast<f32>((render::GetTimeInSeconds() - start) * 1000.0);

				frame.m_Stats.m_CpuMs = frame.m_Stats.m_CullMs;
			}
		);
	}

	// Occlusion phase 2: tests what phase 1 left against the pyramid.
	void AddCullPhase2Pass(SceneFrame& frame, u32 levelCount)
	{
		AddPass
		(
			frame.m_Graph,
			"CullPhase2",
			[&frame, levelCount](render::FrameGraphPassBuilder& builder)
			{
				render::SetPassType(builder, render::FrameGraphPassType::COMPUTE);
				ReadBuffer(builder, frame.m_CullRecordsBuffer);
				ReadBuffer(builder, frame.m_MeshRecordsBuffer);
				ReadBuffer(builder, frame.m_HistoryBuffer);

				for (u32 level = 0; level < levelCount; ++level)
				{
					SampleTexture(builder, frame.m_HizLevels[level]);
				}

				WriteBuffer(builder, frame.m_BucketPositionsBuffer);
				WriteBuffer(builder, frame.m_OutputBuffers[1].m_State);
				WriteBuffer(builder, frame.m_OutputBuffers[1].m_VisibleRows);
				WriteBuffer(builder, frame.m_OutputBuffers[1].m_DrawArguments);
			},
			[&frame](const render::FrameGraphPassContext& context)
			{
				const render::GPUCullPyramid resolved = ResolvePyramid(frame, context);
				RecordCull(frame, render::GPUCullPhase::OCCLUSION_PHASE_2, &resolved);
			}
		);
	}

	// Writes the history the next frame's phase 1 draws first.
	void AddUpdateHistoryPass(SceneFrame& frame, u32 levelCount)
	{
		AddPass
		(
			frame.m_Graph,
			"UpdateHistory",
			[&frame, levelCount](render::FrameGraphPassBuilder& builder)
			{
				render::SetPassType(builder, render::FrameGraphPassType::COMPUTE);
				ReadBuffer(builder, frame.m_CullRecordsBuffer);

				for (u32 level = 0; level < levelCount; ++level)
				{
					SampleTexture(builder, frame.m_HizLevels[level]);
				}

				WriteBuffer(builder, frame.m_HistoryBuffer);
				// the frustum / not-occluded counters
				WriteBuffer(builder, frame.m_OutputBuffers[1].m_State);
			},
			[&frame](const render::FrameGraphPassContext& context)
			{
				const render::GPUCullPyramid resolved = ResolvePyramid(frame, context);
				const f64 start = render::GetTimeInSeconds();
				RecordGPUCullHistory(frame.m_Renderer.m_GpuCuller, frame.m_CullView, resolved);
				frame.m_Stats.m_CullMs += static_cast<f32>((render::GetTimeInSeconds() - start) * 1000.0);

				frame.m_Stats.m_CpuMs = frame.m_Stats.m_CullMs;
			}
		);
	}

	// The two-phase occlusion path: phase 1, forward, the pyramid, phase 2, the history, the second forward.
	void AddOcclusionCullPasses(SceneFrame& frame)
	{
		CORE_ASSERT_MESSAGE
		(
			frame.m_UsesGpuCulling && frame.m_UsesOcclusion,
			"the occlusion path is the GPU path with occlusion"
		);

		AddPass
		(
			frame.m_Graph,
			"CullPhase1",
			[&frame](render::FrameGraphPassBuilder& builder)
			{
				render::SetPassType(builder, render::FrameGraphPassType::COMPUTE);
				ReadBuffer(builder, frame.m_CullRecordsBuffer);
				ReadBuffer(builder, frame.m_MeshRecordsBuffer);
				ReadBuffer(builder, frame.m_HistoryBuffer);
				WriteBuffer(builder, frame.m_BucketPositionsBuffer);
				WriteBuffer(builder, frame.m_OutputBuffers[0].m_State);
				WriteBuffer(builder, frame.m_OutputBuffers[0].m_VisibleRows);
				WriteBuffer(builder, frame.m_OutputBuffers[0].m_DrawArguments);
			},
			[&frame](const render::FrameGraphPassContext&)
			{
				RecordCull(frame, render::GPUCullPhase::OCCLUSION_PHASE_1, nullptr);
			}
		);

		AddForwardPass(frame, "Forward", true, 0, false);
		const render::Renderer& renderer = frame.m_Renderer;
		const u32 levelCount =
			render::HizLevelCount(renderer.m_Width, renderer.m_Height, renderer.m_Occlusion.m_MaxPyramidLevels);

		for (u32 pass = 0; pass < render::HizPassCount(levelCount); ++pass)
		{
			AddHizPass(frame, pass, levelCount);
		}

		AddCullPhase2Pass(frame, levelCount);
		AddUpdateHistoryPass(frame, levelCount);
		AddForwardPass(frame, "ForwardPhase2", false, 1, true);
	}

	// Imports the preview target and adds the culling and forward passes of the chosen path, then the optional readback.
	void AddScenePasses(SceneFrame& frame, bool hasReadback)
	{
		const render::Renderer& renderer = frame.m_Renderer;
		frame.m_Target = ImportTexture
		(
			frame.m_Graph,
			{
				.m_DebugName = "Preview",
				.m_Width = renderer.m_Width,
				.m_Height = renderer.m_Height,
				.m_Format = render::TextureFormat::RGBA8,
			},
			false,
			PackTextureHandle(renderer.m_ColorTarget)
		);

		MarkOutput(frame.m_Graph, frame.m_Target);

		if (!frame.m_UsesGpuCulling)
		{
			AddForwardPass(frame, "Forward", true, -1, true);
		}
		else if (!frame.m_UsesOcclusion)
		{
			AddFrustumCullPasses(frame);
		}
		else
		{
			AddOcclusionCullPasses(frame);
		}

		if (hasReadback)
		{
			AddPass
			(
				frame.m_Graph,
				"Readback",
				[&frame](render::FrameGraphPassBuilder& builder)
				{
					ReadbackTexture(builder, frame.m_Target);
				},
				[](const render::FrameGraphPassContext&)
				{
				}
			);
		}
	}

	// --- the frame as a graph.
	// Buffers are imported: their GPU objects outlive the frame.
	//
	// The passes are:
	//       Uploads (transfer)                 the table copies recorded above, flushed
	//       Particles (compute)                optional GPU particle simulation
	//       GPU culling, one of
	//         Cull (compute)                   frustum only: reset, count, offsets, scatter
	//         CullPhase1 -> Forward ->         what was drawn last frame, drawn first (depth and colour cleared)
	//         HizPass0..n (compute) ->         the depth pyramid, HIZ_LEVELS_PER_PASS levels per pass
	//         CullPhase2 -> UpdateHistory ->   the rest tested against the pyramid; the history for the next frame
	//         ForwardPhase2                    loads colour and depth, draws what phase 2 found
	//     (CPU culling has just the Forward pass)
	//
	// After them:
	//   - A Readback pass when the caller wants the pixels.
	//
	// Depth store op:
	//   - A depth nobody samples is DONT_CARE: on a tile GPU it never leaves tile memory.
	//   - With occlusion it is stored once, because the pyramid reads it.
	void BuildFrameGraph(SceneFrame& frame, bool hasReadback)
	{
		ResetFrameGraph(frame.m_Graph);
		ImportSceneBuffers(frame);
		AddUploadsPass(frame);
		AddParticlesPass(frame);
		AddScenePasses(frame, hasReadback);
	}

	// Compiles and executes the frame graph; an invalid graph is logged and gives a default (failed) result.
	render::FrameGraphExecuteResult ExecuteSceneGraph(SceneFrame& frame)
	{
		render::Renderer& renderer = frame.m_Renderer;
		render::FrameGraphExecuteResult executed;

		if (CompileFrameGraph(frame.m_Graph, renderer.m_FrameGraphPool))
		{
			executed = ExecuteFrameGraph
			(
				frame.m_Graph,
				renderer.m_FrameGraphPool,
				renderer.m_FrameGraphGpuPool,
				frame.m_Device,
				renderer.m_Context
			);

			renderer.m_LastPreparedPassCount = executed.m_PreparedPassCount;
			TrimGPUPool(renderer.m_FrameGraphPool, renderer.m_FrameGraphGpuPool, frame.m_Device);
		}
		else
		{
			CORE_LOG_ERROR("render: frame graph invalid: %s", DescribeFrameGraph(frame.m_Graph).c_str());
		}

		return executed;
	}

	// Queues the read back of the culling counters of each phase.
	void QueueCullStateReadbacks(SceneFrame& frame, u32 stateBytes)
	{
		CORE_ASSERT_MESSAGE(frame.m_UsesGpuCulling, "only the GPU path has cull counters");
		render::Renderer& renderer = frame.m_Renderer;
		renderer.m_StateReadback.clear();
		renderer.m_SecondStateReadback.clear();
		// The counters come back with the frame (a few hundred bytes) for the statistics.
		QueueBufferReadback(frame.m_Device, renderer.m_GpuCuller.m_Outputs[0].m_State, stateBytes, &renderer.m_StateReadback);

		if (frame.m_UsesOcclusion)
		{
			QueueBufferReadback
			(
				frame.m_Device,
				renderer.m_GpuCuller.m_Outputs[1].m_State,
				stateBytes,
				&renderer.m_SecondStateReadback
			);
		}
	}

	// Reads a word without assuming the byte buffer has u32 alignment.
	u32 ReadCullStateWord(const std::vector<u8>& state, u32 word)
	{
		u32 value;
		std::memcpy(&value, state.data() + static_cast<size_t>(word) * sizeof(value), sizeof(value));

		return value;
	}

	// Adds the counters of one culling phase to the frame statistics.
	void AccumulateCullState(SceneFrame& frame, const std::vector<u8>& state, u32 set)
	{
		CORE_ASSERT_MESSAGE(set < render::CULL_OUTPUT_SET_COUNT, "a phase has one of the cull output sets");

		render::FrameStats& stats = frame.m_Stats;
		const u32 slots = frame.m_Renderer.m_GpuCuller.m_MeshSlotCount;
		const u32 buckets = frame.m_Renderer.m_GpuCuller.m_BucketCount;
		stats.m_InstancesVisible += ReadCullStateWord(state, render::GPUCullStateExtraWord(buckets, render::CULL_STATE_TOTAL));

		// a bucket is (level, mesh slot): level * slots + slot
		for (u32 bucket = 0; bucket < buckets && slots > 0; ++bucket)
		{
			const u32 count = ReadCullStateWord(state, bucket);
			stats.m_DrawCalls += count != 0 ? 1u : 0u;
			stats.m_TrianglesSubmitted +=
				static_cast<u64>(render::MeshLODIndexCount(frame.m_Meshes.m_Pool.m_Items[bucket % slots], bucket / slots) / 3) *
				count;
		}

		if (set == 1)
		{
			stats.m_InstancesOccluded =
				ReadCullStateWord(state, render::GPUCullStateExtraWord(buckets, render::CULL_STATE_FRUSTUM_COUNT)) -
				ReadCullStateWord(state, render::GPUCullStateExtraWord(buckets, render::CULL_STATE_NOT_OCCLUDED_COUNT));
		}
	}

	// Reads the counters of this frame (EndFrame has waited for the GPU): drawn instances, draw calls and triangles over the phases.
	void CollectCullStats(SceneFrame& frame, u32 stateBytes)
	{
		const render::Renderer& renderer = frame.m_Renderer;
		render::FrameStats& stats = frame.m_Stats;
		stats.m_InstancesTotal = LiveInstanceCount(frame.m_Instances);
		stats.m_InstancesVisible = 0;
		stats.m_InstancesOccluded = 0;
		stats.m_DrawCalls = 0;
		stats.m_TrianglesSubmitted = 0;
		const std::vector<u8>* readbacks[render::CULL_OUTPUT_SET_COUNT] =
		{
			&renderer.m_StateReadback,
			&renderer.m_SecondStateReadback,
		};

		for (u32 set = 0; set < (frame.m_UsesOcclusion ? render::CULL_OUTPUT_SET_COUNT : 1u); ++set)
		{
			if (readbacks[set]->size() < stateBytes)
			{
				continue;
			}

			AccumulateCullState(frame, *readbacks[set], set);
		}
	}
} // namespace

namespace render
{
	void DefaultShaderDirectory(char* out, u32 size)
	{
		const char* base = SDL_GetBasePath();
		std::snprintf(out, size, "%sShaders", base ? base : "./");
	}

	bool LoadShaderBlobs(const char* directory, bool usesSpirv, render::ShaderBlobs& blobs)
	{
		blobs = render::ShaderBlobs{};
		const bool hasVertexShader =
			ReadShaderBlobForBackend(directory, "Forward", "VSMain", usesSpirv, blobs.m_VertexSpirv, blobs.m_VertexDxil);

		bool hasFragmentShader = false;

		if (hasVertexShader)
		{
			hasFragmentShader = ReadShaderBlobForBackend
			(
				directory,
				"Forward",
				"PSMain",
				usesSpirv,
				blobs.m_FragmentSpirv,
				blobs.m_FragmentDxil
			);
		}

		const bool ok = hasVertexShader && hasFragmentShader;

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
			ReadShaderBlob(directory, "ForwardBindless.VSBindlessHeap.spv", blobs.m_BindlessHeapVertexSpirv);

			ReadShaderBlob(directory, "ForwardBindless.PSBindlessHeap.spv", blobs.m_BindlessHeapFragmentSpirv);

			ReadShaderBlob(directory, "ForwardBindless.VSBindlessAddress.spv", blobs.m_BindlessAddressVertexSpirv);

			ReadShaderBlob(directory, "ForwardBindless.PSBindlessAddress.spv", blobs.m_BindlessAddressFragmentSpirv);

			ReadShaderBlob(directory, "ForwardBindless.VSBindlessHeapNoTangent.spv", blobs.m_BindlessHeapNoTangentVertexSpirv);

			ReadShaderBlob
			(
				directory,
				"ForwardBindless.PSBindlessHeapNoTangent.spv",
				blobs.m_BindlessHeapNoTangentFragmentSpirv
			);

			ReadShaderBlob
			(
				directory,
				"ForwardBindless.VSBindlessAddressNoTangent.spv",
				blobs.m_BindlessAddressNoTangentVertexSpirv
			);

			ReadShaderBlob
			(
				directory,
				"ForwardBindless.PSBindlessAddressNoTangent.spv",
				blobs.m_BindlessAddressNoTangentFragmentSpirv
			);
		}

		if (!ok)
		{
			CORE_LOG_WARNING
			(
				"render: shader blobs not found in %s (run Tools/CompileShaders.py; needs DXC from the Vulkan SDK)",
				directory
			);
		}

		return ok;
	}

	GraphicsPipelineHandle ChooseBindlessForwardPipeline(const Renderer& renderer, bool usesEnvironment)
	{
		if (usesEnvironment)
		{
			return renderer.m_Environment.m_BindlessSurfacePipeline;
		}

		const bool hasBindlessNoTangentPipeline = !core::IsNullHandle(renderer.m_BindlessNoTangentPipeline);
		const bool canDrawWithoutTangents = !renderer.m_HasNormalMaps && hasBindlessNoTangentPipeline;

		return canDrawWithoutTangents ? renderer.m_BindlessNoTangentPipeline : renderer.m_BindlessPipeline;
	}

	bool ShouldReadGPUCullStats(const Renderer& renderer, bool usesGpuCulling)
	{
		return usesGpuCulling && renderer.m_ReadsCullStats;
	}

	render::GraphicsPipelineDesc MakeBindlessForwardPipelineDesc(ShaderHandle vertexShader, ShaderHandle fragmentShader)
	{
		render::GraphicsPipelineDesc pipeline = MakeForwardPipelineDesc(vertexShader, fragmentShader);
		pipeline.m_Attributes[pipeline.m_AttributeCount++] =
		{
			.m_Location = 4,
			.m_Slot = 0,
			.m_Format = VertexFormat::BYTE4_NORM,
			.m_Offset = offsetof(render::Vertex, m_Tangent),
		};

		pipeline.m_IsBindless = true;

		return pipeline;
	}

	render::GraphicsPipelineDesc MakeBindlessNoTangentPipelineDesc(ShaderHandle vertexShader, ShaderHandle fragmentShader)
	{
		render::GraphicsPipelineDesc pipeline = MakeForwardPipelineDesc(vertexShader, fragmentShader);
		pipeline.m_IsBindless = true;

		return pipeline;
	}

	render::GraphicsPipelineDesc MakeForwardPipelineDesc(ShaderHandle vertexShader, ShaderHandle fragmentShader)
	{
		render::GraphicsPipelineDesc pipeline;
		pipeline.m_DebugName = "forward";
		pipeline.m_VertexShader = vertexShader;
		pipeline.m_FragmentShader = fragmentShader;
		pipeline.m_Slots[0] = { .m_Stride = VERTEX_STRIDE, .m_IsPerInstance = false };
		pipeline.m_Slots[1] = { .m_Stride = INSTANCE_ROW_STRIDE, .m_IsPerInstance = true };
		pipeline.m_SlotCount = 2;
		pipeline.m_Attributes[0] =
		{
			.m_Location = 0,
			.m_Slot = 0,
			.m_Format = VertexFormat::FLOAT3,
			.m_Offset = offsetof(render::Vertex, m_Position),
		};

		pipeline.m_Attributes[1] =
		{
			.m_Location = 1,
			.m_Slot = 0,
			.m_Format = VertexFormat::FLOAT3,
			.m_Offset = offsetof(render::Vertex, m_Normal),
		};

		pipeline.m_Attributes[2] =
		{
			.m_Location = 2,
			.m_Slot = 0,
			.m_Format = VertexFormat::FLOAT2,
			.m_Offset = offsetof(render::Vertex, m_Uv),
		};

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
		render::Renderer& renderer,
		render::Device& device,
		u32 width,
		u32 height,
		const render::ShaderBlobs& blobs,
		const RenderContext& context,
		u32 requestedSampleCount
	)
	{
		renderer = render::Renderer{};
		renderer.m_Device = &device;
		renderer.m_Context = context;
		renderer.m_Width = width;
		renderer.m_Height = height;
		renderer.m_SampleCount = ChooseSampleCount(requestedSampleCount, device.m_Capabilities.m_AttachmentSampleCounts);
		renderer.m_ColorTarget = CreatePreviewColorTarget(device, width, height);
		renderer.m_VertexShader = CreateShader
		(
			device,
			{ .m_DebugName = "forward.VSMain",
			  .m_Stage = render::ShaderStage::VERTEX,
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
			  .m_Stage = render::ShaderStage::FRAGMENT,
			  .m_EntryPoint = "PSMain",
			  .m_Spirv = blobs.m_FragmentSpirv.data(),
			  .m_SpirvSize = static_cast<u32>(blobs.m_FragmentSpirv.size()),
			  .m_Dxil = blobs.m_FragmentDxil.data(),
			  .m_DxilSize = static_cast<u32>(blobs.m_FragmentDxil.size()),
			  .m_StorageBufferCount = 1,
			  .m_UniformBufferCount = 1 }
		);

		render::GraphicsPipelineDesc pipeline = MakeForwardPipelineDesc(renderer.m_VertexShader, renderer.m_FragmentShader);

		pipeline.m_DepthFormat = ChooseSceneDepthFormat(device.m_Capabilities);
		pipeline.m_SampleCount = renderer.m_SampleCount; // the packed copy below keeps it
		renderer.m_Pipeline = render::CreateGraphicsPipeline(device, pipeline);
		CreateBindlessPipeline(renderer, blobs);

		const bool hasPackedVertexSPIRV = !blobs.m_PackedVertexSpirv.empty();
		const bool hasPackedVertexDXIL = !blobs.m_PackedVertexDxil.empty();

		if (hasPackedVertexSPIRV || hasPackedVertexDXIL)
		{
			renderer.m_PackedVertexShader = CreateShader
			(
				device,
				{ .m_DebugName = "forward.VSMainPacked",
				  .m_Stage = render::ShaderStage::VERTEX,
				  .m_EntryPoint = "VSMainPacked",
				  .m_Spirv = blobs.m_PackedVertexSpirv.data(),
				  .m_SpirvSize = static_cast<u32>(blobs.m_PackedVertexSpirv.size()),
				  .m_Dxil = blobs.m_PackedVertexDxil.data(),
				  .m_DxilSize = static_cast<u32>(blobs.m_PackedVertexDxil.size()),
				  .m_StorageBufferCount = 1,
				  .m_UniformBufferCount = 1 }
			);

			render::GraphicsPipelineDesc packed = pipeline;
			packed.m_DebugName = "forwardPacked";
			packed.m_VertexShader = renderer.m_PackedVertexShader;
			renderer.m_PackedPipeline = render::CreateGraphicsPipeline(device, packed);
		}

		const bool hasColorTarget = !core::IsNullHandle(renderer.m_ColorTarget);
		const bool hasPipeline = !core::IsNullHandle(renderer.m_Pipeline);
		const bool ok = hasColorTarget && hasPipeline;

		if (!ok)
		{
			DestroyRenderer(renderer);
		}

		return ok;
	}

	bool EnableGPUCulling(render::Renderer& renderer, const char* shaderDir)
	{
		renderer.m_IsGpuCullingReady = CreateGPUCuller(renderer.m_GpuCuller, *renderer.m_Device, shaderDir);

		return renderer.m_IsGpuCullingReady;
	}

	void DestroyRenderer(render::Renderer& renderer)
	{
		if (renderer.m_Device != nullptr)
		{
			render::Device& device = *renderer.m_Device;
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
			DestroyGraphicsPipeline(device, renderer.m_BindlessNoTangentPipeline);
			DestroyShader(device, renderer.m_BindlessNoTangentVertexShader);
			DestroyShader(device, renderer.m_BindlessNoTangentFragmentShader);
			DestroyBuffer(device, renderer.m_FrameData);
			DestroyShader(device, renderer.m_VertexShader);
			DestroyShader(device, renderer.m_FragmentShader);
			DestroyTexture(device, renderer.m_ColorTarget);
			DestroyGPUPool(renderer.m_FrameGraphGpuPool, device);
			DestroyGPUCuller(renderer.m_GpuCuller);
		}

		renderer = render::Renderer{};
	}

	bool ResizeRenderer(render::Renderer& renderer, u32 width, u32 height)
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
		const render::TextureHandle resized = CreatePreviewColorTarget(*renderer.m_Device, width, height);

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

	void CopyFrameDataStats(const render::Device& device, render::FrameStats& stats)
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

	// Renders one frame of the scene tables into the renderer's colour target and optionally reads it back.
	//
	// Who calls it:
	//   - The stress tool, the preview and the editor feed.
	//
	// Testing:
	//   - The table code (RenderTables.cpp, Cull.cpp) makes no device call, so it can be tested without a GPU.
	//
	// The steps, in order:
	//   1. Choose the culling path.
	//      It is the DOD CPU path (CullInstances + sort + draw stream) or the GPU-driven tier (GPUCuller.cpp).
	//   2. Sync the GPU mirror of the tables, uploading only what changed.
	//      Changes are found by geometry/material version numbers and dirty row blocks.
	//
	//   3. Build the frame graph (Forward pass writing the colour target, optional Readback pass) and execute it.
	//      On the CPU path the Forward pass's prepare job does the cull, sort and stream.
	//      The Uploads pass then uploads the row list it built.
	//   4. Fill FrameStats (timings, counts, bytes) for the stats panel and the benchmarks.
	bool RenderScene(
		render::Renderer& renderer,
		const render::MeshTable& meshes,
		const render::MaterialTable& materials,
		render::InstanceTable& instances,
		const render::CullView& cullView,
		const render::ViewParameters& view,
		render::FrameStats& stats,
		std::vector<u8>* readback
	)
	{
		PROFILE_ZONE("render::RenderScene");

		if (renderer.m_Context.m_Jobs == nullptr)
		{
			CORE_LOG_ERROR("RenderScene: the renderer has no job system (pass a RenderContext to CreateRenderer)");

			return false;
		}

		render::Device& device = *renderer.m_Device;
		const f64 frameStart = render::GetTimeInSeconds();

		if (!BeginFrame(device))
		{
			return false;
		}

		// Before either cull path reads the table: rows of a removed mesh would draw the mesh that took its slot.
		HideInstancesOfRemovedMeshes(instances, meshes);

		SceneFrame frame(renderer, meshes, materials, instances, cullView, view, stats);
		ChooseFramePath(frame);
		const f64 syncStart = render::GetTimeInSeconds();
		u32 dirtyRows = 0;

		const bool areTablesSynced = SyncTables(frame, dirtyRows);

		if (!areTablesSynced)
		{
			return AbandonFrame(renderer);
		}

		const bool areDrawBuffersReady = PrepareDrawBuffers(frame);

		if (!areDrawBuffersReady)
		{
			return AbandonFrame(renderer);
		}

		if (frame.m_UsesGpuCulling)
		{
			// the culling passes add their recording time
			stats.m_CullMs = stats.m_CpuMs = stats.m_SortMs = stats.m_StreamMs = 0.0f;
			// only the CPU path builds a draw stream
			stats.m_PipelineChanges = stats.m_MeshChanges = stats.m_StreamWords = 0;
		}

		stats.m_DirtyRowsUploaded = dirtyRows;
		// the Uploads pass adds the row list
		stats.m_UploadMs = static_cast<f32>((render::GetTimeInSeconds() - syncStart) * 1000.0);

		BuildFrameGraph(frame, readback != nullptr);
		const render::FrameGraphExecuteResult executed = ExecuteSceneGraph(frame);
		const u32 stateBytes = render::GPUCullStateExtraWord(renderer.m_GpuCuller.m_BucketCount, CULL_STATE_EXTRA_WORDS) *
			static_cast<u32>(sizeof(u32));

		const bool readsCullStats = ShouldReadGPUCullStats(renderer, frame.m_UsesGpuCulling);

		if (readsCullStats)
		{
			QueueCullStateReadbacks(frame, stateBytes);
		}

		stats.m_RenderPasses = frame.m_Graph.m_Stats.m_RenderPassCount;
		stats.m_ComputePasses = frame.m_Graph.m_Stats.m_ComputePassCount;
		stats.m_AttachmentBytes = frame.m_Graph.m_Stats.m_AttachmentBytes;
		const bool isSubmitted = FinishFrameGraph(device, executed, readback);
		CopyFrameDataStats(device, stats);

		if (renderer.m_Particles != nullptr)
		{
			NoteParticleFrameEnd(*renderer.m_Particles, isSubmitted);
		}

		if (!isSubmitted)
		{
			ForgetUploadedTables(renderer);
		}

		const bool ok = isSubmitted && executed.m_Ok;

		const bool hasStateReadback = renderer.m_StateReadback.size() >= stateBytes;

		if (readsCullStats && hasStateReadback)
		{
			CollectCullStats(frame, stateBytes);
		}

		stats.m_GpuTimestampMs = static_cast<f32>(device.m_LastFrameGpuMilliseconds);
		// wall time of the whole frame incl. the GPU wait
		stats.m_GpuMs = static_cast<f32>((render::GetTimeInSeconds() - frameStart) * 1000.0);

		return ok;
	}
} // namespace render
