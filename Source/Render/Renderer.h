// Source/Render/Renderer.h
// Renderer: the forward renderer (SDL GPU and Vulkan backends). Owns the GPU mirror of the tables (geometry registry, instance
// records, materials) and uploads only what changed. Culls and sorts on the CPU (Cull.h) or culls on the GPU (GPUCuller.h), and
// draws into an offscreen colour texture that can be read back (material preview, screenshots, golden tests).

#pragma once

#include <vector>

#include "Cull.h"
#include "Device.h"
#include "EnvironmentLighting.h"
#include "FrameGraph/FrameGraph.h"
#include "FrameGraph/FrameGraphExecutor.h"
#include "GPUCuller.h"
#include "RenderSystems.h"
#include "RenderTables.h"

#include "Core/BasicTypes.h"
#include "Core/Math.h"

namespace render
{
	struct ShaderBlobs
	{
		std::vector<u8> m_VertexSpirv;
		std::vector<u8> m_VertexDxil;
		std::vector<u8> m_FragmentSpirv;
		std::vector<u8> m_FragmentDxil;
		// Native Vulkan bindless variants (ForwardBindless.*.spv, optional): heap indices or buffer addresses in push constants.
		std::vector<u8> m_BindlessHeapVertexSpirv;
		std::vector<u8> m_BindlessHeapFragmentSpirv;
		std::vector<u8> m_BindlessAddressVertexSpirv;
		std::vector<u8> m_BindlessAddressFragmentSpirv;
		// The same four without the tangent (ForwardBindless.*NoTangent.spv, optional): for frames with no normal-mapped
		// material.
		std::vector<u8> m_BindlessHeapNoTangentVertexSpirv;
		std::vector<u8> m_BindlessHeapNoTangentFragmentSpirv;
		std::vector<u8> m_BindlessAddressNoTangentVertexSpirv;
		std::vector<u8> m_BindlessAddressNoTangentFragmentSpirv;
		// The vertex shader of the packed instance record (ForwardPacked.VSMainPacked, optional): Renderer::m_UsesPackedInstances.
		std::vector<u8> m_PackedVertexSpirv;
		std::vector<u8> m_PackedVertexDxil;
	};

	// Reads Forward.VSMain and Forward.PSMain (written by Tools/CompileShaders.py) from `directory` in the one format the
	// backend takes (usesSpirv: UsesSPIRVShaders, Device.h): .spv, or .dxil; the vectors of the other format stay empty. The
	// bindless variants exist as SPIR-V only and may be missing. Replaces the contents of `blobs`; false when a forward
	// shader cannot be read.
	bool LoadShaderBlobs(const char* directory, bool usesSpirv, ShaderBlobs& blobs);

	// <folder of the executable>/Shaders
	void DefaultShaderDirectory(char* out, u32 size);

	// a renderer that has uploaded no mesh geometry yet
	inline constexpr u32 NO_GEOMETRY_VERSION = 0xffffffffu;
	inline constexpr u32 NO_MATERIAL_VERSION = 0xffffffffu; // the same for the material table

	// texture + sampler pairs per material, fragment set 2
	inline constexpr u32 MATERIAL_TEXTURE_SLOT_COUNT = 4;

	// Replaces the fixed forward pixel shader with a compiled material (MaterialProgram.h): the pipeline, and the
	// bytes of the material parameter block that go to fragment uniform slot 0 (the frame constants then move to slot 1).
	struct MaterialBinding
	{
		GraphicsPipelineHandle m_Pipeline;
		// every slot must hold a texture (the program fills empty ones)
		TextureHandle m_Textures[MATERIAL_TEXTURE_SLOT_COUNT];
		const void* m_Parameters = nullptr;
		u32 m_ParameterBytes = 0;
	};

	// Image based lighting of the forward pass, set by SetRendererEnvironment; all null = none.
	struct RendererEnvironment
	{
		ShaderHandle m_SurfaceShader;
		ShaderHandle m_SkyVertexShader;
		ShaderHandle m_SkyFragmentShader;
		GraphicsPipelineHandle m_SurfacePipeline;
		GraphicsPipelineHandle m_SkyPipeline;
		// Native Vulkan with the bindless tier: the surface drawn with the model's textures (ForwardEnvironmentBindless.hlsl).
		// Null elsewhere (and when its blobs are missing): m_SurfacePipeline then draws the material factors only.
		ShaderHandle m_BindlessSurfaceShader;
		GraphicsPipelineHandle m_BindlessSurfacePipeline;
		EnvironmentTextures m_Textures;
		f32 m_ShIrradiance[SH_COEFFICIENT_COUNT][4] = {};
		u32 m_SpecularMipCount = 1;
	};

	// What ForwardEnvironmentBindless.hlsl reads of the environment, stored in the frame buffer after the frame constants
	// (BindlessTableLayout.hlsli checks the offsets).
	struct BindlessEnvironmentConstants
	{
		f32 m_Sh[SH_COEFFICIENT_COUNT][4]; // irradiance / pi, rgb in xyz
		f32 m_ExposureAndSpecularMip[4]; // x exposure, y highest specular mip, z yaw, w unused
	};

	// How the attached environment is shown; may change between frames.
	struct RendererEnvironmentSettings
	{
		f32 m_Yaw = 0.0f; // radians the lighting and the backdrop are turned around +Y
		f32 m_Exposure = 1.0f; // multiplies the linear light before the filmic curve
		// brightest radiance the backdrop shows (0 = no limit); the lighting keeps its range
		f32 m_BackgroundPeak = 0.0f;
	};

	struct Renderer
	{
		Device* m_Device = nullptr;
		// the application's job system, set by CreateRenderer; RenderScene needs it
		RenderContext m_Context;
		u32 m_Width = 0;
		u32 m_Height = 0;
		TextureHandle m_ColorTarget;
		// Samples per pixel of the forward passes (CreateRenderer's choice, fixed for the renderer's life: every pipeline it
		// draws with is made for it). Above SINGLE_SAMPLE the forward passes draw into a multisampled colour and depth of the
		// frame graph and resolve the colour into m_ColorTarget when they end; the depth is resolved
		// (with MAX) only for the Hi-Z occlusion pass (see m_Occlusion).
		u32 m_SampleCount = SINGLE_SAMPLE;
		ShaderHandle m_VertexShader;
		ShaderHandle m_FragmentShader;
		GraphicsPipelineHandle m_Pipeline;
		// Native Vulkan with the bindless tier: the same forward shading with no per-draw descriptor sets (ForwardBindless.hlsl);
		// used instead of m_Pipeline when it exists and no compiled material is bound.
		ShaderHandle m_BindlessVertexShader;
		ShaderHandle m_BindlessFragmentShader;
		GraphicsPipelineHandle m_BindlessPipeline;
		// The bindless forward shading without the tangent: no vertex attribute 4 and no tangent interpolant. Bound instead of
		// m_BindlessPipeline (without an environment) while no material has a normal map; null when its blobs are missing.
		ShaderHandle m_BindlessNoTangentVertexShader;
		ShaderHandle m_BindlessNoTangentFragmentShader;
		GraphicsPipelineHandle m_BindlessNoTangentPipeline;
		// whether any material of the uploaded table has a normal map; true until the table is first synced
		bool m_HasNormalMaps = true;
		// the bindless pipeline reads the tables through buffer addresses
		bool m_UsesBufferAddresses = false;
		BufferHandle m_FrameData; // the frame constants as a storage buffer (bindless pipeline)
		// Experiment switch, off by default: upload the 32-byte InstancePackedGPU instead of the 64-byte InstanceGPU and draw
		// with ForwardPacked.VSMainPacked. Used only by the fixed-shader pipeline (m_Pipeline): the bindless pipeline and a
		// compiled material read InstanceGPU, so those frames keep the 64-byte record whatever this says.
		bool m_UsesPackedInstances = false;
		ShaderHandle m_PackedVertexShader;
		// m_Pipeline with the packed vertex shader (null when its blob is missing)
		GraphicsPipelineHandle m_PackedPipeline;
		// the record m_Instances holds now: a change of record uploads every row
		bool m_AreInstancesPacked = false;
		// GPU mirror of the CPU tables.
		BufferHandle m_Vertices;
		BufferHandle m_Indices;
		BufferHandle m_Instances;
		BufferHandle m_Materials;
		// per-draw-order list of instance rows (instance-rate vertex attribute)
		BufferHandle m_InstanceRows;
		u32 m_VertexBytes = 0;
		u32 m_IndexBytes = 0;
		// of m_Instances (the rows it holds depend on the record, see m_AreInstancesPacked)
		u32 m_InstanceCapacityBytes = 0;
		u32 m_MaterialBytes = 0;
		u32 m_InstanceRowsCapacity = 0;
		// MeshTable::m_GeometryVersion the GPU buffers hold; later changes come from its log
		u32 m_GeometryVersion = NO_GEOMETRY_VERSION;
		u32 m_MaterialVersion = NO_MATERIAL_VERSION;
		// MeshTable::m_TableId that m_GeometryVersion counts for (0 = none yet)
		u64 m_MeshTableId = 0;
		u64 m_MaterialTableId = 0; // the same for MaterialTable and m_MaterialVersion
		FrameGraph m_FrameGraph; // rebuilt every frame
		FrameGraphPool m_FrameGraphPool; // transient texture slots, persists across frames
		FrameGraphGPUPool m_FrameGraphGpuPool; // their GPU textures
		// prepare jobs the last RenderScene ran: 1 on the CPU path (Forward builds its stream), 0 on the GPU path
		u32 m_LastPreparedPassCount = 0;
		// optional (ParticleSystem.h): simulated before and drawn inside the forward pass
		struct ParticleSystem* m_Particles = nullptr;
		GPUCuller m_GpuCuller; // compute culling, created by EnableGPUCulling
		// Level-of-detail error tolerance of the CPU path in pixels (CullView::m_LodMaxErrorPixels; the GPU path reads
		// m_GpuCuller.m_LodMaxErrorPixels): 0 = always the full mesh. The editor scales both with the thermal policy.
		f32 m_CpuLodMaxErrorPixels = LOD_MAX_ERROR_PIXELS;
		bool m_IsGpuCullingReady = false;
		CullMode m_CullMode = CullMode::CPU;
		// GPU culling only: read back the culler's state buffer each frame to fill FrameStats (visible/occluded/draws/
		// triangles). True by default so stats panels and tests see the counts; set false to skip the per-frame buffer readback.
		bool m_ReadsCullStats = true;
		// The last RenderScene took the GPU-driven path (set by RenderScene; the editor reads it). AUTO's hysteresis: after a GPU
		// frame the next stays on it down to GPU_CULL_STAY_MIN_INSTANCES (ShouldAutoUseGPUCulling). An application that remakes a
		// renderer for a new scene may carry it over.
		bool m_DidLastFrameUseGpuCulling = false;
		// GPU culling only: two-phase Hi-Z occlusion (GPUCuller.h) when m_Occlusion.m_IsEnabled. The Hi-Z build samples the
		// forward pass's depth; with more than one sample it samples that depth resolved with MAX (the farthest sample), which
		// needs Capabilities::m_SupportsDepthResolveMax (native Vulkan). Without it RenderScene logs once and culls by the
		// frustum alone (AllowsOcclusion in Renderer.cpp).
		OcclusionSettings m_Occlusion;
		bool m_HasReportedOcclusionSampleCount = false; // the log line above was written
		std::vector<u8> m_SecondStateReadback; // counters of the occlusion phase 2
		// an upload failed part way: the next frame uploads every instance row
		bool m_AreInstancesStale = false;
		// the instance-table changes this renderer's GPU copy already holds
		DirtyRowsReader m_InstanceReader;
		// the culler's tables are behind the instance table (CPU frames do not feed it)
		bool m_IsGpuCullerStale = true;
		std::vector<u8> m_StateReadback;
		// set by the material preview; a null pipeline means the fixed shader
		MaterialBinding m_MaterialBinding;
		// With an environment attached (and no compiled material) the forward passes draw the backdrop and light the instances
		// with it, through their own pipeline instead of m_Pipeline, m_PackedPipeline or m_BindlessPipeline.
		RendererEnvironment m_Environment;
		RendererEnvironmentSettings m_EnvironmentSettings;
		FrameScratch m_Scratch;
		DrawList m_DrawStream;
		std::vector<RowRange> m_RowRanges;
		std::vector<MaterialGPU> m_MaterialStaging;
	};

	// What the shader needs besides the tables.
	struct ViewParameters
	{
		core::Mat4 m_ViewProjection;
		core::Vec3 m_CameraPosition;
		core::Vec3 m_LightDirection = { -0.4f, -0.8f, -0.45f }; // direction the light travels
		core::Vec3 m_LightColor = { 3.0f, 2.9f, 2.7f };
		core::Vec3 m_AmbientColor = { 0.18f, 0.2f, 0.24f };
		f32 m_ClearColor[4] = { 0.07f, 0.075f, 0.09f, 1.0f };
		// camera axes in world space, for particle billboards
		core::Vec3 m_CameraRight = { 1.0f, 0.0f, 0.0f };
		core::Vec3 m_CameraUp = { 0.0f, 1.0f, 0.0f };
		f32 m_ParticleTimeStep = 1.0f / 60.0f; // time step of the particle simulation of this frame
	};

	// The device and context dependencies must outlive the renderer. False if the target or forward pipeline cannot be created;
	// resources created by this call are released on failure. `requestedSampleCount`: samples per pixel of the forward passes
	// (SampleCount.h); the device's nearest supported count at or below it becomes Renderer::m_SampleCount. One sample by
	// default, so tests and golden images stay exact; the views the user looks at ask for DEFAULT_VIEW_SAMPLE_COUNT.
	bool CreateRenderer
	(
		Renderer& renderer,
		Device& device,
		u32 width,
		u32 height,
		const ShaderBlobs& blobs,
		const RenderContext& context,
		u32 requestedSampleCount = SINGLE_SAMPLE
	);

	// Creates the GPU culling pipelines (Cull.CS*.spv / .dxil in `shaderDir`); false when they are not available. Then
	// renderer.m_CullMode = CullMode::GPU or AUTO selects the GPU-driven path.
	bool EnableGPUCulling(Renderer& renderer, const char* shaderDirectory);

	void DestroyRenderer(Renderer& renderer);

	// Changes the size of the colour target (outside BeginFrame/EndFrame); no-op when unchanged. False when the size is zero
	// or the new target cannot be created: the renderer then keeps the old size.
	bool ResizeRenderer(Renderer& renderer, u32 width, u32 height);

	// Attaches `ibl` (replacing an earlier one): the lit pipelines from ForwardEnvironment.*.spv / .dxil in `shaderDirectory`
	// and the environment textures. Call outside BeginFrame/EndFrame. False when the shaders or textures are not available;
	// the renderer then has no environment.
	bool SetRendererEnvironment(Renderer& renderer, const BakedIBL& ibl, const char* shaderDirectory);

	// Back to the single directional light; nothing to do without an environment.
	void ClearRendererEnvironment(Renderer& renderer);

	bool HasRendererEnvironment(const Renderer& renderer);

	// True when the attached environment lights the surfaces with their textures: the bindless surface pipeline exists.
	bool HasBindlessEnvironment(const Renderer& renderer);

	// The bindless pipeline a forward pass binds: the environment's surface pipeline when `usesEnvironment`; else the
	// tangent-less one while no material has a normal map and it exists; else the full one (m_BindlessPipeline).
	[[nodiscard]] GraphicsPipelineHandle ChooseBindlessForwardPipeline(const Renderer& renderer, bool usesEnvironment);

	// True when RenderScene should queue and collect the GPU culler's state readbacks for this frame.
	[[nodiscard]] bool ShouldReadGPUCullStats(const Renderer& renderer, bool usesGpuCulling);

	// The environment's constants for the bindless surface shader in this frame (the settings may change between frames).
	BindlessEnvironmentConstants MakeBindlessEnvironmentConstants(const Renderer& renderer);

	// Parts of RenderScene, inside its forward pass. The sky binds its own pipeline and draws; the surface call binds the
	// fragment resources of m_Environment.m_SurfacePipeline, which the caller has bound.
	void RecordEnvironmentSky(Renderer& renderer, const ViewParameters& view);

	void BindEnvironmentSurface(Renderer& renderer, const ViewParameters& view);

	// The vertex layout and state of the forward pipelines.
	GraphicsPipelineDesc MakeForwardPipelineDesc(ShaderHandle vertexShader, ShaderHandle fragmentShader);

	// The same for the bindless shaders: the vertex also carries its tangent (location 4), and the layout is the heap's.
	GraphicsPipelineDesc MakeBindlessForwardPipelineDesc(ShaderHandle vertexShader, ShaderHandle fragmentShader);

	// The bindless pipeline of the tangent-less shaders: the forward vertex layout (no attribute 4) with the bindless layout.
	GraphicsPipelineDesc MakeBindlessNoTangentPipelineDesc(ShaderHandle vertexShader, ShaderHandle fragmentShader);

	// Snapshot the native Vulkan frame-data rings; other backends report zero slots and peaks.
	void CopyFrameDataStats(const Device& device, FrameStats& stats);

	// One frame: sync dirty tables, cull + sort + build the stream, draw, submit. `readback` (optional) receives the RGBA8 pixels
	// of the colour target, tightly packed, top row first. Fills `stats` (CPU timings, uploads, draw counts).
	bool RenderScene
	(
		Renderer& renderer,
		const MeshTable& meshes,
		const MaterialTable& materials,
		InstanceTable& instances,
		const CullView& cullView,
		const ViewParameters& view,
		FrameStats& stats,
		std::vector<u8>* readback
	);
} // namespace render
