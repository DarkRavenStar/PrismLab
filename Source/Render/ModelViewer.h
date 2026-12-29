// Source/Render/ModelViewer.h
// PBR model viewer: a ModelAsset (glTF or built in) drawn with metallic-roughness PBR and image based lighting
// (Shaders/PBR.hlsl), an orbit camera and a switchable environment, offscreen like every other renderer entry point.
// One frame graph pass draws the environment as the background and then every opaque and alpha-masked instance; a second
// pass (merged into the same render pass) draws the alpha-blended instances back to front without writing depth.
//
// Usage:
//   ModelViewer viewer;  CreateModelViewer(viewer, device, 512, 512, shaderDirectory);
//   ViewerSetModel(viewer, model);  ViewerSetEnvironment(viewer, ibl);
//   ViewerRender(viewer, { .m_Yaw = 0.5f }, &pixels);          // RGBA8, top row first
//   DestroyModelViewer(viewer);
// ViewerSetModel and ViewerSetEnvironment run their own short GPU frame (they upload); call them outside BeginFrame/EndFrame.

#pragma once

#include <span>
#include <string>
#include <vector>

#include "CameraControls.h"
#include "Device.h"
#include "FrameGraph/FrameGraph.h"
#include "FrameGraph/FrameGraphExecutor.h"
#include "GraphMaterialPipelines.h"
#include "IBL.h"
#include "Lights.h"
#include "MaterialCompile.h"
#include "MaterialProgram.h"
#include "MeshOptimize.h"
#include "ModelAsset.h"
#include "PBRConstants.h"
#include "Renderer.h" // DefaultShaderDirectory: the folder of the compiled shaders next to the executable
#include "TextureCache.h"
#include "TextureCompression.h"
#include "ViewerBloom.h" // ViewerBloomSettings, VIEWER_MAX_BLOOM_LEVELS
#include "ViewerDrawLists.h" // ViewerDraw, ViewerMaterial

#include "Core/Array.h"
#include "Core/BasicTypes.h"
#include "Material/IR.h"
#include "Material/ShaderService.h"

namespace render
{
	// graph material and background: base colour, metal-rough, normal, occlusion, emissive, specular cube, BRDF table, shadow map
	inline constexpr u32 VIEWER_TEXTURE_SLOT_COUNT = 8;
	// The model pixel shader (PBR.hlsl) has PBR_MODEL_SAMPLER_COUNT (PBRConstants.h): the same first eight plus the extension textures.
	inline constexpr u32 SAMPLER_SLOT_SHADOW = 7;

	// The colour format the forward passes draw into: linear HDR light, kept above 1 for bloom and exposure. The post pass
	// (Shaders/Post.hlsl) turns it into the RGBA8 ModelViewer::m_ColorTarget.
	inline constexpr TextureFormat VIEWER_HDR_FORMAT = TextureFormat::RGBA16F;

	// The 32-bit HDR format of tile GPUs: half the bytes of RGBA16F per pixel, and within the 32 bits per pixel that Mali Valhall
	// GPUs before the G710 can keep frame-buffer compressed (AFBC). No alpha and no sign, 6 / 6 / 5 mantissa bits; none of the
	// viewer's HDR passes reads alpha (Post.hlsl writes 1 and reads .rgb, blending uses source alpha only). Sources: Arm GPU Best
	// Practices Developer Guide, 7.7 "HDR rendering" and 8.9 "AFBC textures for Vulkan" (developer.arm.com/documentation/101897).
	inline constexpr TextureFormat VIEWER_PACKED_HDR_FORMAT = TextureFormat::RG11B10F;

	// Which format the viewer's HDR passes (scene, transmission chain, bloom chain) draw into.
	enum class ViewerHDRFormat : u8
	{
		AUTO, // VIEWER_PACKED_HDR_FORMAT on a tile GPU that can blend into it, else VIEWER_HDR_FORMAT
		RGBA16F, // always VIEWER_HDR_FORMAT
		RG11B10F, // VIEWER_PACKED_HDR_FORMAT where the device can blend into it, else VIEWER_HDR_FORMAT
	};

	// The HDR colour format for `request` on a device with `capabilities`. A tile GPU is one with lazily allocated memory
	// (DEVICE_TIER_TRANSIENT): on desktop GPUs AUTO keeps RGBA16F, so their pictures do not change. Pure: tested without a GPU.
	[[nodiscard]] TextureFormat ChooseViewerHDRFormat(const Capabilities& capabilities, ViewerHDRFormat request);

	// How much room the model gets around its bounding sphere when it is fitted (ModelViewerPasses.cpp; the transmission test's
	// probe computes where the sphere lands with the same value).
	inline constexpr f32 VIEWER_FIT_MARGIN = 1.08f;

	struct ViewerCamera
	{
		f32 m_Yaw = VIEWER_START_YAW; // radians around +Y
		f32 m_Pitch = VIEWER_START_PITCH; // radians above the horizon
		f32 m_DistanceScale = 1.0f; // multiple of the distance that fits the model
		f32 m_FieldOfView = 0.7f; // vertical, radians
		f32 m_Exposure = 1.0f;
		// radians around +Y; model view and direct lights stay fixed
		f32 m_EnvironmentRotation = 0.0f;
		// Brightest radiance the visible backdrop shows (0 = no limit): above it the backdrop is compressed towards twice this value, so
		// a sunlit wall does not blow out the frame or feed the bloom, while the lighting of the model still uses the full range.
		f32 m_BackgroundPeak = 0.0f;
	};

	// The range ViewerRender and HashViewerPicture accept for the fields of ViewerCamera that the fit maths divides by
	// or looks along (ClampViewerCamera): a field of view of 0 would put the eye at infinity, a distance scale of 0 or less
	// inside or behind the model, and a pitch of +-pi/2 makes the view direction parallel to the up axis.
	inline constexpr f32 VIEWER_ACCEPTED_MIN_FIELD_OF_VIEW = 0.05f; // radians, about 2.9 degrees
	inline constexpr f32 VIEWER_ACCEPTED_MAX_FIELD_OF_VIEW = 3.0f; // radians, under pi
	inline constexpr f32 VIEWER_ACCEPTED_MIN_DISTANCE_SCALE = 0.01f;
	inline constexpr f32 VIEWER_ACCEPTED_MAX_DISTANCE_SCALE = 1000.0f;

	// `view` with field of view, distance scale and pitch (CAMERA_ELEVATION_LIMIT) moved into their ranges; a value that
	// is not a number takes the default of ViewerCamera. ViewerRender and HashViewerPicture apply it themselves. Pure.
	[[nodiscard]] ViewerCamera ClampViewerCamera(const ViewerCamera& view);

	// One simplified level of a primitive in the viewer's index buffer (MeshOptimize.h builds them at import).
	struct ViewerLODRange
	{
		u32 m_FirstIndex = 0; // into the shared index buffer
		u32 m_IndexCount = 0;
		f32 m_Error = 0.0f; // local units
	};

	// What the last ViewerRender gave the device, and the CPU time of its stages in the order they run (m_DrawListMs falls
	// inside the graph stage and is not counted in m_GraphMs).
	struct ViewerFrameCost
	{
		// the background triangle included; one per instanced batch (ViewerDrawBatch)
		u32 m_DrawCalls = 0;
		// per pass and per material, none per draw: instance transforms come from m_InstanceBuffer
		u32 m_UniformPushes = 0;
		// of every draw above, every instance counted, and the one triangle of each post pass
		u64 m_TrianglesSubmitted = 0;
		u64 m_BytesUploaded = 0; // through the device's upload ring: the instance rows and indices that changed
		u64 m_VertexUniformBytes = 0; // payload of the pushes, without the device's alignment
		u64 m_FragmentUniformBytes = 0;
		// fullscreen draws after the forward passes: the bloom levels and the composite
		u32 m_PostPasses = 0;
		f32 m_SetupMs = 0.0f; // camera, lights, shadow fit, graph material poll
		f32 m_BeginFrameMs = 0.0f;
		// BuildViewerDrawListsSystem, the level of detail choice and BuildViewerDrawBatchesSystem
		f32 m_DrawListMs = 0.0f;
		f32 m_GraphMs = 0.0f; // declaring and compiling the frame graph
		f32 m_RecordMs = 0.0f; // the passes' commands (ExecuteFrameGraph)
		// EndFrame: submit, the wait for the GPU and the readback when pixels are asked for
		f32 m_SubmitMs = 0.0f;
		f32 m_TotalMs = 0.0f; // the whole call
	};

	struct ModelViewer
	{
		// A viewer with its arrays on the heap; CreateModelViewer replaces it with one on the caller's allocator.
		ModelViewer()
			: ModelViewer(core::HeapAllocator()) {}

		// The arrays of the model (draws, materials, samplers, LOD tables, textures, lights) allocate from `allocator`: the
		// viewer has no hidden heap. It must outlive the viewer.
		explicit ModelViewer(core::Allocator allocator)
			: m_Allocator(allocator)
			, m_ModelLights(allocator)
			, m_Samplers(allocator)
			, m_LodRanges(allocator)
			, m_LodErrors(allocator)
			, m_Draws(allocator)
			, m_Materials(allocator)
			, m_ModelTextures(allocator)
		{
		}

		// where the arrays below get their memory (CreateModelViewer's `allocator`); declared first: they are built from it
		core::Allocator m_Allocator{};
		Device* m_Device = nullptr;
		u32 m_Width = 0;
		u32 m_Height = 0;
		// the format of the HDR passes, fixed by CreateModelViewer (ChooseViewerHDRFormat): every HDR pipeline is built for it
		TextureFormat m_HdrFormat = VIEWER_HDR_FORMAT;
		ShaderHandle m_ModelVertexShader;
		ShaderHandle m_ModelFragment;
		// Alpha-masked materials of the opaque pass (Shaders/PBR.hlsl PSModelMasked): the only model pixel shader with a discard,
		// so the other draws keep early depth testing on tile GPUs. The same single-sided / mirrored / double-sided trio as
		// m_ModelPipeline.
		ShaderHandle m_MaskedFragment;
		GraphicsPipelineHandle m_MaskedPipeline;
		GraphicsPipelineHandle m_MaskedPipelineDoubleSided;
		GraphicsPipelineHandle m_MaskedPipelineMirrored;
		ShaderHandle m_BackgroundVertex;
		ShaderHandle m_BackgroundFragment;
		GraphicsPipelineHandle m_ModelPipeline;
		GraphicsPipelineHandle m_ModelPipelineDoubleSided;
		// alpha blending, depth test without depth write (the transparent pass)
		GraphicsPipelineHandle m_BlendPipeline;
		GraphicsPipelineHandle m_BlendPipelineDoubleSided;
		// A transform that mirrors (negative determinant) turns the winding of the triangles around: single-sided draws of such
		// an instance cull with the opposite front face.
		GraphicsPipelineHandle m_ModelPipelineMirrored;
		GraphicsPipelineHandle m_BlendPipelineMirrored;
		GraphicsPipelineHandle m_BackgroundPipeline;
		// Transmissive materials (KHR_materials_transmission, Shaders/PBR.hlsl PSModelTransmission): drawn after the opaque pass with
		// the opaque scene as a blurred, atlas-packed texture to refract (SceneColorAtlas.h). No blending: the surface adds the scene
		// it shows through itself. Same single-sided / mirrored / double-sided trio as the other model pipelines.
		ShaderHandle m_TransmissionFragment;
		GraphicsPipelineHandle m_TransmissionPipeline;
		GraphicsPipelineHandle m_TransmissionPipelineDoubleSided;
		GraphicsPipelineHandle m_TransmissionPipelineMirrored;
		// The blended surfaces behind the glass, in the picture the glass refracts (Shaders/PBR.hlsl PSModelBehindGlass): the depth
		// of the nearest glass, then the surfaces farther than it. The shader culls, so one pipeline serves every variant.
		// Null until a model with glass and blended surfaces is loaded.
		ShaderHandle m_BehindGlassFragment;
		ShaderHandle m_GlassDepthFragment;
		GraphicsPipelineHandle m_BehindGlassPipeline;
		GraphicsPipelineHandle m_GlassDepthPipeline;
		SamplerHandle m_GlassDepthSampler; // the slot needs one; the shader loads texels
		ShaderHandle m_SceneDownFragment; // one level of the blurred chain of the opaque scene
		ShaderHandle m_SceneAtlasFragment; // packs the chain into the atlas
		GraphicsPipelineHandle m_SceneDownPipeline;
		GraphicsPipelineHandle m_SceneAtlasPipeline;
		// Post-processing (Shaders/Post.hlsl): the passes after the forward passes, all on one fullscreen triangle.
		ShaderHandle m_PostVertexShader;
		ShaderHandle m_BloomBrightFragment;
		ShaderHandle m_BloomDownFragment;
		ShaderHandle m_BloomUpFragment;
		ShaderHandle m_CompositeFragment;
		GraphicsPipelineHandle m_BloomBrightPipeline; // scene -> first bloom level, m_HdrFormat
		GraphicsPipelineHandle m_BloomDownPipeline;
		GraphicsPipelineHandle m_BloomUpPipeline;
		GraphicsPipelineHandle m_CompositePipeline; // scene + bloom -> m_ColorTarget, RGBA8
		// bilinear, clamped: the post passes read float targets through it
		SamplerHandle m_PostSampler;
		ViewerBloomSettings m_Bloom;
		// Direct lights: the table, the model's own lights (glTF) among them, and the shadow pass.
		LightTable m_Lights;
		// the table entries that came from the model; replaced with the next model
		core::Array<LightHandle> m_ModelLights;
		ShadowSettings m_Shadow;
		TextureHandle m_ShadowMap; // D16 depth target, sampled by the forward pass
		// compares with the shadow map's depths (PBRLighting.hlsli, ShadowVisibility)
		SamplerHandle m_ShadowSampler;
		ShaderHandle m_ShadowVertexShader;
		ShaderHandle m_ShadowFragmentShader;
		GraphicsPipelineHandle m_ShadowPipeline;
		ShaderHandle m_ShadowMaskVertexShader; // alpha-tested shadows for MASK materials
		ShaderHandle m_ShadowMaskFragmentShader;
		GraphicsPipelineHandle m_ShadowMaskPipeline;
		// the finished picture, RGBA8 (sRGB encoded): what the editor shows and ViewerRender reads back
		TextureHandle m_ColorTarget;
		FrameGraph m_FrameGraph;
		FrameGraphPool m_FrameGraphPool;
		FrameGraphGPUPool m_FrameGraphGpuPool;
		// Model.
		BufferHandle m_Vertices; // PackedVertex (PackedVertex.h), the primitives back to back
		BufferHandle m_Indices;
		// One DrawConstantsVertex row (transform and normal rows) per entry of m_Draws, read by the model's vertex shaders as
		// a storage buffer. Uploaded by ViewerSetModel, and again by the first ViewerRender after ViewerSetInstanceTransforms
		// (m_IsInstanceBufferDirty): a frame that only moves the camera uploads none of it.
		BufferHandle m_InstanceBuffer;
		// The per-instance vertex stream (slot 1): a row of m_InstanceBuffer per instance of every batch of the frame
		// (ViewerDrawLists::m_InstanceIndices), uploaded by every ViewerRender. Room for every draw twice: as a shadow caster
		// and in one camera pass.
		BufferHandle m_InstanceIndexBuffer;
		bool m_IsInstanceBufferDirty = false;
		// of m_Indices: 16-bit when every primitive of the model fits
		IndexType m_IndexType = IndexType::UINT32;
		// one per ModelAsset sampler, then the default; owned, destroyed with the model
		core::Array<SamplerHandle> m_Samplers;
		core::Array<ViewerLODRange> m_LodRanges; // the levels of every primitive, back to back
		// m_Error of each range, in the same order (SelectLODByErrors)
		core::Array<f32> m_LodErrors;
		// pick a level per draw by its screen-space error; false always draws the full mesh
		bool m_UsesLods = true;
		// the largest screen-space error in pixels a level may show (SelectLODByErrors); the editor scales it with the thermal
		// policy (Thermal.h GetLODErrorScale)
		f32 m_LodMaxErrorPixels = LOD_MAX_ERROR_PIXELS;
		core::Array<ViewerDraw> m_Draws;
		core::Array<ViewerMaterial> m_Materials;
		// refilled by every ViewerRender; kept so that a steady frame allocates nothing for it
		ViewerDrawLists m_DrawLists;
		// everything ViewerSetModel created, destroyed with the model
		core::Array<TextureHandle> m_ModelTextures;
		// Texture compression of model images (TextureCompression.h). Set before ViewerSetModel; the job system is its argument.
		bool m_IsTextureCompressionEnabled = true; // false: RGBA8 only (golden images, comparisons)
		CompressionQuality m_TextureQuality = CompressionQuality::BALANCED;
		// compressed files are kept here (TextureCache.h); empty = no cache
		std::string m_TextureCacheDirectory;
		TextureHandle m_DefaultWhite; // base colour, metal-rough, occlusion, emissive
		TextureHandle m_DefaultNormal;
		// of the model as loaded: the orbit centre and the camera distance
		core::Sphere m_BoundingSphere;
		// grown to hold every shown draw: the clip planes and the shadow
		core::Sphere m_GrownBoundingSphere;
		// Environment.
		TextureHandle m_SpecularCube;
		// the backdrop alone (BakedIBL::m_Background); null = drawn from m_SpecularCube
		TextureHandle m_BackgroundCube;
		TextureHandle m_BrdfLut;
		f32 m_ShIrradiance[SH_COEFFICIENT_COUNT][4] = {};
		u32 m_SpecularMipCount = 1;
		// of the newest ViewerSetGraphMaterial; the pipelines built from it keep it
		AlphaMode m_GraphSubmitAlphaMode = AlphaMode::OPAQUE_SURFACE;
		// Material graph (ViewerSetGraphMaterial): the generated surface lit by the same image based lighting.
		std::string m_ShaderDirectory;
		std::string m_PBRLightingText; // PBRLighting.hlsli of m_ShaderDirectory, read by the first ViewerSetGraphMaterial
		// The submits of the graph material: state, error and parameter block (MaterialCompile.h).
		MaterialCompile m_GraphCompile;
		bool m_UsesGraphMaterial = false;
		// the last good set; a failed rebuild leaves it in place
		GraphMaterialPipelines m_GraphPipelines;
		// For mirrored instances: built from that set's shader and replaced together with the set.
		GraphicsPipelineHandle m_GraphPipelineMirrored;
		GraphicsPipelineHandle m_GraphPipelineDoubleSided; // the same for double-sided parts: culls nothing
		// the viewer owns them; empty slots read white
		TextureHandle m_GraphTextures[MATERIAL_TEXTURE_SLOT_COUNT];
		// Moved by every Viewer* call that replaces or edits data of the picture that HashViewerPicture does not read itself:
		// the model, the environment, the instance transforms and visibility, a graph texture. Code that writes that data
		// (m_Draws, m_Materials, m_Samplers, the LOD tables, the buffers and textures) another way moves it too.
		u64 m_ContentRevision = 0;
		ViewerFrameCost m_FrameCost; // of the last ViewerRender
	};

	// Loads the shaders of PBR.hlsl and Post.hlsl (PBR.<entry> and Post.<entry>, .spv or .dxil) from `shaderDirectory`; false
	// when one the viewer needs is missing.
	// `allocator` is kept in viewer.m_Allocator: the light table and every array of the model (draws, materials, samplers, LOD
	// tables, textures, lights) allocate from it, and it must outlive the viewer.
	bool CreateModelViewer
	(
		ModelViewer& viewer,
		Device& device,
		u32 width,
		u32 height,
		const char* shaderDirectory,
		core::Allocator allocator = core::HeapAllocator(),
		ViewerHDRFormat hdrFormat = ViewerHDRFormat::AUTO // ChooseViewerHDRFormat picks viewer.m_HdrFormat from it
	);

	void DestroyModelViewer(ModelViewer& viewer);

	// Changes the picture size (outside BeginFrame/EndFrame); no-op when unchanged. False when the size is zero or the new
	// colour target cannot be created: the viewer then keeps the old size.
	bool ResizeModelViewer(ModelViewer& viewer, u32 width, u32 height);

	// Uploads the model (vertices, indices, images with mips, materials, samplers). Replaces the previous model.
	//
	// Threads:
	//   - The images are prepared and uploaded one after the other (PrepareModelImage).
	//   - With `jobs` that work runs on the caller's job system.
	//   - It runs the blocks of a compressed image in parallel, or the rows of each level of an RGBA8 mip chain.
	//   - The GPU uploads stay serial.
	//
	// Errors:
	//   - False when the vertex or index data could not be created, uploaded or submitted: the previous model stays.
	//   - An image that fails on its own leaves its materials with the default textures.
	//
	// `prepared` (optional, one per model image):
	//   - It holds pixels already made by PrepareModelImage off this thread. Those images are only uploaded.
	//   - An empty entry is prepared here.
	//
	// `allocator`:
	//   - It supplies the temporary packed vertices, offsets, indices and index bytes.
	//   - The viewer's own arrays use viewer.m_Allocator.
	bool ViewerSetModel
	(
		ModelViewer& viewer,
		const ModelAsset& model,
		jobs::JobSystem* jobs = nullptr,
		const std::vector<PreparedModelImage>* prepared = nullptr,
		core::Allocator allocator = core::HeapAllocator()
	);

	// Appends one draw per instance of `model` to viewer.m_Draws, each from its primitive's slice in `primitiveSlices` (one per
	// primitive); `fallbackIndex` is the material of an instance whose material is missing or out of range. An instance that
	// names a primitive without a slice is skipped with a log. Makes no device call (ViewerSetModel runs it; exposed for tests).
	void BuildViewerDraws
	(
		ModelViewer& viewer,
		const ModelAsset& model,
		const core::Array<ViewerDraw>& primitiveSlices,
		u32 fallbackIndex
	);

	// Reserves, in the viewer's arrays, room for every record `model` adds (textures, samplers and materials with the
	// defaults, draws, LOD tables, lights), so that the pushes that fill them cannot fail. False when viewer.m_Allocator is
	// out of memory: no array then changes its count. Makes no device call (ViewerSetModel runs it; exposed for tests).
	bool ReserveModelRecords(ModelViewer& viewer, const ModelAsset& model);

	// Appends every primitive's indices and simplified levels to `indices`.
	//
	// Outputs:
	//   - Fills each primitive's slice in `primitiveSlices` (one per primitive).
	//   - `baseVertices` gives each primitive's first vertex.
	//   - Appends the LOD ranges to the viewer and sets `largestVertexCount`.
	//
	// Errors and needs:
	//   - False when the allocator of `indices` is out of memory, with nothing appended.
	//   - Needs the viewer's LOD arrays reserved first (ReserveModelRecords).
	//   - Makes no device call (ViewerSetModel runs it; exposed for tests).
	bool BuildModelIndices
	(
		ModelViewer& viewer,
		const ModelAsset& model,
		const core::Array<u32>& baseVertices,
		core::Array<u32>& indices,
		core::Array<ViewerDraw>& primitiveSlices,
		size_t& largestVertexCount
	);

	// Replaces the world matrix (and normal rows) of draw i, which is ModelAsset::m_Instances[i] of the model last set, and hides the
	// draws whose `shown` byte is 0. A draw past the end of a shorter `shown` (or of an empty one) is shown again. Cheap: no GPU work, the next ViewerRender uses them.
	// The editor scene (Source/Scene, ExportInstanceWorlds) feeds this.
	void ViewerSetInstanceTransforms(ModelViewer& viewer, std::span<const core::Affine> worlds, std::span<const u8> shown);

	// Uploads the lighting built by BuildIBL and the source for the background. Replaces the previous environment. False
	// when a texture could not be created or filled: the viewer then holds no environment and ViewerRender draws nothing.
	bool ViewerSetEnvironment(ModelViewer& viewer, const BakedIBL& ibl);

	// ---- material graph: replaces the model's own materials with a compiled graph (Source/Material), lit by the environment.
	//
	// Inputs:
	//   - `materialHlsl` is material::EmitHLSL text (swatch entry or not).
	//   - `params` is one value per slot.
	//   - `parameterPlaces` is where the text reads each (material::PlaceParameters).
	//
	// Compile:
	//   - It runs on the service's threads.
	//   - The previous pipeline (or the model's own materials) keeps drawing until the new one is ready.
	//   - Needs the shader directory of CreateModelViewer to contain PBRLighting.hlsli (CompileShaders.py copies it there).
	void ViewerSetGraphMaterial
	(
		ModelViewer& viewer,
		material::ShaderService& service,
		u64 key,
		const std::string& materialHlsl,
		const std::vector<material::Vec4>& parameters,
		const std::vector<material::ParameterPlace>& parameterPlaces,
		AlphaMode alphaMode
	);

	// How a text file of the shader directory is read: ReadShaderBlob (ShaderBlobs.h), or a test's own.
	using ShaderFileReader = bool (*)(const char* directory, const char* fileName, std::vector<u8>& out);

	// Fills viewer.m_PBRLightingText with PBRLighting.hlsli of viewer.m_ShaderDirectory, once per viewer (ViewerSetGraphMaterial
	// runs it; exposed for tests). False when the file cannot be read.
	bool LoadViewerLightingText(ModelViewer& viewer, ShaderFileReader read);

	// Binds an image to the graph texture slot 0..MATERIAL_TEXTURE_SLOT_COUNT-1 (prism_texture) with its mip levels; runs its
	// own short frame. `prepared` (optional) is what PrepareGraphImage (TextureCache.h) gave for the image; without it the levels
	// are made here, on `jobs` when it is not null. Transactional: on false (bad arguments, `prepared` without levels, creation or
	// upload failure) the slot keeps what it had.
	bool ViewerSetGraphTexture
	(
		ModelViewer& viewer,
		u32 slot,
		const ModelImage& image,
		jobs::JobSystem* jobs = nullptr,
		const PreparedModelImage* prepared = nullptr
	);

	// The same from RGBA8 pixels (sRGB colours when isSrgb).
	bool ViewerSetGraphTexture(ModelViewer& viewer, u32 slot, const u8* rgba, u32 width, u32 height, bool isSrgb = false);

	// Unbinds the graph texture slot: it reads white again.
	void ViewerClearGraphTexture(ModelViewer& viewer, u32 slot);

	// true = draw with the graph material (once its pipeline is ready), false = the model's own materials.
	void ViewerUseGraphMaterial(ModelViewer& viewer, bool isUsed);

	// Lets go of the graph material: the model's own materials draw until the pipeline of a later ViewerSetGraphMaterial is ready,
	// also when that one is refused or does not compile. For a material that has nothing to do with the one before.
	void ViewerForgetGraphMaterial(ModelViewer& viewer);

	// Creates the pipelines when a compile finished (ViewerRender calls it every frame; no blocking).
	MaterialProgramState ViewerPollGraphMaterial(ModelViewer& viewer);

	// Blocks until the service is idle, then polls (tests, tools).
	MaterialProgramState ViewerWaitGraphMaterial(ModelViewer& viewer);

	// ---- direct lights. The viewer always has the image based lighting; lights add to it. The model's own KHR_lights_punctual
	// lights are added by ViewerSetModel. Up to MAX_SHADER_LIGHTS enabled lights are used, in table order.
	LightHandle ViewerAddLight(ModelViewer& viewer, const LightRecord& light);

	bool ViewerRemoveLight(ModelViewer& viewer, LightHandle handle);

	void ViewerClearLights(ModelViewer& viewer); // all lights, the model's too

	// the glTF file's own lights on or off
	void ViewerSetModelLightsEnabled(ModelViewer& viewer, bool isEnabled);

	// Biases, filter and resolution of the shadow map (a new resolution recreates the map; call outside BeginFrame/EndFrame).
	bool ViewerSetShadowSettings(ModelViewer& viewer, const ShadowSettings& settings);

	// Bloom on or off and its shape (takes effect with the next ViewerRender; part of HashViewerPicture). Values are clamped to
	// what the shaders handle.
	void ViewerSetBloom(ModelViewer& viewer, const ViewerBloomSettings& settings);

	// Number of bloom levels a picture of width x height gets for `requested` (none when the picture is under 16 texels a side):
	// every level halves the one before and the smallest keeps at least 8 texels on its short side.
	u32 ViewerBloomLevelCount(u32 width, u32 height, u32 requested);

	// Draws one frame; `pixels` (optional) receives the RGBA8 picture.
	bool ViewerRender(ModelViewer& viewer, const ViewerCamera& view, std::vector<u8>* pixels);

	// A number over everything the picture of ViewerRender(viewer, view) depends on.
	//
	// Use:
	//   - While it is unchanged, another render gives the same picture, so a caller that kept the last one need not render.
	//   - It reads the viewer, allocates nothing and makes no device call.
	//
	// The inputs, and where each one is in the number:
	//   - picture size: m_Width, m_Height
	//   - camera orbit, environment rotation, field of view, exposure: every ViewerCamera field
	//   - model (geometry, images, materials, samplers, levels of detail): m_ContentRevision
	//   - instance transforms and visibility (the editor's scene): m_ContentRevision
	//   - environment (specular cube, BRDF table, irradiance, mip count): m_ContentRevision, handles
	//   - bloom settings: their values
	//   - level-of-detail switch and error tolerance, bounding sphere (camera fit and shadow fit): their values
	//
	// Lights, shadows, materials and targets:
	//   - lights: the packed rows the shader reads, which also name the shadow caster and its direction
	//     It is not the light handles: lights removed and added again with the same values leave the picture as it is.
	//   - shadow settings and the shadow map (a new resolution is a new texture): their values, handle
	//   - material graph (in use or not, the pipelines of the newest compiled shader, its parameter block, its textures):
	//     the flag, blob hash and handles, the values, m_ContentRevision
	//   - the colour target and default textures (a new device or viewer): handles
	//
	// Why that is enough:
	//   - Nothing in the shaders depends on time.
	//   - The model and its textures are uploaded in full before their call returns.
	//
	// The caller's part:
	//   - A compile that finished is in the number only after ViewerPollGraphMaterial built its pipelines, so poll first.
	//   - Whatever the caller copies the picture to (a window texture the system can lose) is its own to track.
	u64 HashViewerPicture(const ModelViewer& viewer, const ViewerCamera& view);
} // namespace render
