// Source/Render/ModelViewer.h
// PBR model viewer: a ModelAsset (glTF or built in) drawn with metallic-roughness PBR and image based lighting
// (Shaders/Pbr.hlsl), an orbit camera and a switchable environment, offscreen like every other renderer entry point.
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

#include "Device.h"
#include "FrameGraph/FrameGraph.h"
#include "FrameGraph/FrameGraphExecutor.h"
#include "GraphMaterialPipelines.h"
#include "Ibl.h"
#include "Lights.h"
#include "MaterialProgram.h"
#include "MeshOptimize.h"
#include "ModelAsset.h"
#include "PbrConstants.h"
#include "Renderer.h" // DefaultShaderDirectory: the folder of the compiled shaders next to the executable
#include "TextureCompression.h"

#include "Core/BasicTypes.h"
#include "Material/Ir.h"
#include "Material/ShaderService.h"

namespace render
{
	constexpr u32 VIEWER_TEXTURE_SLOT_COUNT =
		8; // graph material and background: base colour, metal-rough, normal, occlusion, emissive, specular cube, BRDF table, shadow map
	// The model pixel shader (Pbr.hlsl) has PBR_MODEL_SAMPLER_COUNT (PbrConstants.h): the same first eight plus the extension textures.
	constexpr u32 SAMPLER_SLOT_SHADOW = 7;

	struct ViewerCamera
	{
		f32 m_Yaw = 0.6f; // radians around +Y
		f32 m_Pitch = 0.25f; // radians above the horizon
		f32 m_DistanceScale = 1.0f; // multiple of the distance that fits the model
		f32 m_FieldOfView = 0.7f; // vertical, radians
		f32 m_Exposure = 1.0f;
	};

	// One simplified level of a primitive in the viewer's index buffer (MeshOptimize.h builds them at import).
	struct ViewerLodRange
	{
		u32 m_FirstIndex = 0; // into the shared index buffer
		u32 m_IndexCount = 0;
		f32 m_Error = 0.0f; // local units
	};

	struct ViewerDraw
	{
		u32 m_FirstIndex = 0;
		u32 m_IndexCount = 0;
		u32 m_FirstLod = 0; // into ModelViewer::m_LodRanges
		u32 m_LodCount = 0; // 0 = no simplified levels
		f32 m_WorldScale = 1.0f; // largest axis scale of the instance: turns a level's local error into world units
		PrimitiveStreamSlice m_Streams; // where the primitive's vertices start in each vertex stream; indices count from there
		u32 m_Material = 0; // index into ModelViewer::m_Materials
		core::Vec3 m_LocalCenter; // centre of the primitive's bounding sphere in model space
		core::Vec3 m_WorldCenter; // the same in world space: the sort key of the transparent pass
		core::Affine m_WorldFromLocal;
		f32 m_NormalRows[12] = {}; // inverse transpose of the linear part, 3 rows of 4
		bool m_IsVisible = true; // false: skipped by every pass (a hidden scene node)
	};

	struct ViewerMaterial
	{
		PbrMaterialConstants m_Constants; // what the shader reads (PackPbrMaterial)
		TextureHandle m_Textures[PBR_TEXTURE_SLOT_COUNT]; // per slot; the defaults when the model has none
		u32 m_Samplers[PBR_TEXTURE_SLOT_COUNT] = {}; // per slot: index into ModelViewer::m_Samplers
		AlphaMode m_AlphaMode = AlphaMode::OPAQUE_SURFACE;
		bool m_IsDoubleSided = false;
	};

	struct ModelViewer
	{
		Device* m_Device = nullptr;
		u32 m_Width = 0;
		u32 m_Height = 0;
		ShaderHandle m_ModelVertexShader;
		ShaderHandle m_ModelFragment;
		ShaderHandle m_BackgroundVertex;
		ShaderHandle m_BackgroundFragment;
		GraphicsPipelineHandle m_ModelPipeline;
		GraphicsPipelineHandle m_ModelPipelineDoubleSided;
		GraphicsPipelineHandle m_BlendPipeline; // alpha blending, depth test without depth write (the transparent pass)
		GraphicsPipelineHandle m_BlendPipelineDoubleSided;
		GraphicsPipelineHandle m_BackgroundPipeline;
		// Direct lights: the table, the model's own lights (glTF) among them, and the shadow pass.
		LightTable m_Lights;
		std::vector<LightHandle>
			m_ModelLights; // the table entries that came from the model; replaced with the next model
		ShadowSettings m_Shadow;
		TextureHandle m_ShadowMap; // D32F depth target, sampled by the forward pass
		ShaderHandle m_ShadowVertexShader;
		ShaderHandle m_ShadowFragmentShader;
		GraphicsPipelineHandle m_ShadowPipeline;
		ShaderHandle m_ShadowMaskVertexShader; // alpha-tested shadows for MASK materials
		ShaderHandle m_ShadowMaskFragmentShader;
		GraphicsPipelineHandle m_ShadowMaskPipeline;
		TextureHandle m_ColorTarget;
		FrameGraph m_FrameGraph;
		FrameGraphPool m_FrameGraphPool;
		FrameGraphGpuPool m_FrameGraphGpuPool;
		// Model.
		BufferHandle m_Vertices;
		BufferHandle m_Indices;
		BufferHandle
			m_TangentStream; // third vertex stream: tangent (xyz, sign), only the primitives that have tangents; may be null
		BufferHandle m_SecondUvs; // second vertex stream: TEXCOORD_1, only the primitives that have it; may be null
		BufferHandle m_ZeroStream; // zeros bound as stream 2 or 3 for a primitive without that attribute; may be null
		std::vector<SamplerHandle>
			m_Samplers; // one per ModelAsset sampler, then the default; owned, destroyed with the model
		std::vector<ViewerLodRange> m_LodRanges; // the levels of every primitive, back to back
		std::vector<f32> m_LodErrors; // m_Error of each range, in the same order (SelectLodByErrors)
		bool m_UsesLods = true; // pick a level per draw by its screen-space error; false always draws the full mesh
		std::vector<ViewerDraw> m_Draws;
		std::vector<ViewerMaterial> m_Materials;
		std::vector<TextureHandle> m_ModelTextures; // everything ViewerSetModel created, destroyed with the model
		// Texture compression of model images (TextureCompression.h). Set before ViewerSetModel; the job system is its argument.
		bool m_IsTextureCompressionEnabled = true; // false: RGBA8 only (golden images, comparisons)
		CompressionQuality m_TextureQuality = CompressionQuality::BALANCED;
		std::string m_TextureCacheDirectory; // compressed files are kept here (TextureCache.h); empty = no cache
		TextureHandle m_DefaultWhite; // base colour, metal-rough, occlusion, emissive
		TextureHandle m_DefaultNormal;
		core::Sphere m_BoundingSphere;
		// Environment.
		TextureHandle m_SpecularCube;
		TextureHandle m_BrdfLut;
		f32 m_ShIrradiance[SH_COEFFICIENT_COUNT][4] = {};
		u32 m_SpecularMipCount = 1;
		// Material graph (ViewerSetGraphMaterial): the generated surface lit by the same image based lighting.
		std::string m_ShaderDirectory;
		material::ShaderService* m_GraphService = nullptr;
		u64 m_GraphKey = 0;
		bool m_UsesGraphMaterial = false;
		std::vector<f32> m_GraphParameters; // float4 per slot of the pipeline in use
		std::vector<f32> m_GraphPendingParameters; // of the newest submit
		GraphMaterialPipelines m_GraphPipelines; // the last good set; a failed rebuild leaves it in place
		u64 m_GraphFailedBlobHash =
			0; // blob whose pipelines could not be built, so it is not rebuilt every frame (0 = none)
		TextureHandle m_GraphTextures[MATERIAL_TEXTURE_SLOT_COUNT]; // the viewer owns them; empty slots read white
		MaterialProgramState m_GraphState = MaterialProgramState::EMPTY;
		std::string m_GraphError;
		u64 m_GraphErrorRevision = 0; // shader result m_GraphError was last copied from (0 = none)
	};

	// Loads pbr.{VSModel,PSModel,VSShadow,PSShadow,VSBackground,PSBackground}.{spv,dxil} from `shaderDirectory`; false when missing.
	bool CreateModelViewer(ModelViewer& viewer, Device& device, u32 width, u32 height, const char* shaderDirectory);
	void DestroyModelViewer(ModelViewer& viewer);

	// Uploads the model (vertices, indices, images with mips, materials, samplers). Replaces the previous model. With `jobs`
	// the images are prepared on the caller's job system: the mip chains of the images that stay RGBA8 in parallel
	// (BuildModelMipChains), the blocks of a compressed image in parallel (CompressTexture); the GPU uploads stay serial.
	bool ViewerSetModel(ModelViewer& viewer, const ModelAsset& model, jobs::JobSystem* jobs = nullptr);
	// Replaces the world matrix (and normal rows) of draw i, which is ModelAsset::m_Instances[i] of the model last set, and hides the
	// draws whose `shown` byte is 0. Shorter spans leave the remaining draws as they are. Cheap: no GPU work, the next ViewerRender uses them.
	// The editor scene (Source/Scene, ExportInstanceWorlds) feeds this.
	void ViewerSetInstanceTransforms(
		ModelViewer& viewer,
		std::span<const core::Affine> worlds,
		std::span<const u8> shown
	);
	// Uploads the lighting built by BuildIbl and the source for the background. Replaces the previous environment.
	bool ViewerSetEnvironment(ModelViewer& viewer, const BakedIbl& ibl);

	// ---- material graph: replaces the model's own materials with a compiled graph (Source/Material), lit by the environment.
	// `materialHlsl` is material::EmitHlsl text (swatch entry or not), `params` its parameter block. The compile runs on the
	// service's threads; the previous pipeline (or the model's own materials) keeps drawing until the new one is ready. Needs the
	// shader directory of CreateModelViewer to contain PbrLighting.hlsli (compile_shaders.py copies it there).
	void ViewerSetGraphMaterial(
		ModelViewer& viewer,
		material::ShaderService& service,
		u64 key,
		const std::string& materialHlsl,
		const std::vector<material::Vec4>& parameters
	);
	// Binds an RGBA8 image to the graph texture slot 0..MATERIAL_TEXTURE_SLOT_COUNT-1 (prism_texture); runs its own short frame.
	bool ViewerSetGraphTexture(ModelViewer& viewer, u32 slot, const u8* rgba, u32 width, u32 height);
	// A value edit of the graph's parameter block: no recompile.
	void ViewerSetGraphParameter(ModelViewer& viewer, u32 slot, const material::Vec4& value);
	// true = draw with the graph material (once its pipeline is ready), false = the model's own materials.
	void ViewerUseGraphMaterial(ModelViewer& viewer, bool isUsed);
	// Creates the pipelines when a compile finished (ViewerRender calls it every frame; no blocking).
	MaterialProgramState ViewerPollGraphMaterial(ModelViewer& viewer);
	// Blocks until the service is idle, then polls (tests, tools).
	MaterialProgramState ViewerWaitGraphMaterial(ModelViewer& viewer);

	// ---- direct lights. The viewer always has the image based lighting; lights add to it. The model's own KHR_lights_punctual
	// lights are added by ViewerSetModel. Up to MAX_SHADER_LIGHTS enabled lights are used, in table order.
	LightHandle ViewerAddLight(ModelViewer& viewer, const LightRecord& light);
	bool ViewerRemoveLight(ModelViewer& viewer, LightHandle handle);
	void ViewerClearLights(ModelViewer& viewer); // all lights, the model's too
	void ViewerSetModelLightsEnabled(ModelViewer& viewer, bool isEnabled); // the glTF file's own lights on or off
	// Biases, filter and resolution of the shadow map (a new resolution recreates the map; call outside BeginFrame/EndFrame).
	bool ViewerSetShadowSettings(ModelViewer& viewer, const ShadowSettings& settings);

	// Draws one frame; `pixels` (optional) receives the RGBA8 picture.
	bool ViewerRender(ModelViewer& viewer, const ViewerCamera& view, std::vector<u8>* pixels);
} // namespace render
