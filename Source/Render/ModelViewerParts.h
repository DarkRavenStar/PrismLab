// Source/Render/ModelViewerParts.h
// What the .cpp files of the model viewer share and nothing outside them needs: shader constants, the data of one
// ViewerRender, small per-draw helpers, and the functions one of these files calls in another. The public interface is
// ModelViewer.h.

#pragma once

#include <vector>

#include "ModelViewer.h"
#include "SceneColorAtlas.h"

#include "Core/BasicTypes.h"

namespace render
{
	// Sizes of the instance streams and of the sampler list of the scene atlas.
	inline constexpr u32 INSTANCE_INDEX_STRIDE = sizeof(u32);
	// Instance indices of one frame at most: every draw once as a shadow caster and once in the opaque or blended pass.
	inline constexpr u32 INSTANCE_INDICES_PER_DRAW = 2;
	// Fragment samplers of the pass that blurs and packs the opaque scene: the scene, an unused second slot (Post.hlsl g_Second) and
	// the chain's levels 1 to SCENE_COLOR_MAX_LEVELS - 1.
	inline constexpr u32 SCENE_ATLAS_SAMPLER_COUNT = 2 + render::SCENE_COLOR_MAX_LEVELS - 1;

	// Constant buffers and pass kinds of one ViewerRender.

	// Mirror of PostConstants in Shaders/Post.hlsl: three float4 rows.
	struct ViewerPostConstants
	{
		f32 m_ExposureBloom[4]; // exposure, bloom intensity, scatter, unused
		f32 m_Threshold[4]; // bright-pass threshold, knee, unused, unused
		// 1 / width and 1 / height of the first texture the pass reads, unused, unused
		f32 m_Texel[4];
	};

	static_assert(sizeof(ViewerPostConstants) == 48);

	// Layouts of the constant buffers in PBR.hlsl.
	struct ViewConstantsVertex
	{
		core::Mat4 m_ViewProjection;
		core::Mat4 m_InverseViewProjection;
	};

	static_assert(sizeof(ViewConstantsVertex) == 128);

	// Mirror of TransmissionConstants in Shaders/PBR.hlsl: what the transmission pass needs to find a refracted ray's pixel.
	struct TransmissionConstants
	{
		core::Mat4 m_ViewProjection;
		// width and height of the opaque scene, number of levels of its chain, unused
		f32 m_Picture[4];
	};

	static_assert(sizeof(TransmissionConstants) == 80);

	// The camera passes of ViewerRender: the opaque scene, the transmission pass, the blended surfaces, the depth of the glass
	// alone, and the blended surfaces that lie behind it, in the picture the glass refracts.
	enum class DrawPass : u8
	{
		OPAQUE_PASS,
		TRANSMISSION,
		BLEND,
		GLASS_DEPTH,
		BLEND_BEHIND_GLASS,
	};

	// What the passes of one ViewerRender share: the viewer, the constants of the frame and the frame graph textures the
	// passes create and read. It lives on ViewerRender's stack and the passes capture it by reference: they run in
	// ExecuteFrameGraph, before ViewerRender returns. The textures and names are members because the passes still use them
	// after the block that adds a pass has ended.
	struct ViewerFrame
	{
		ViewerFrame(render::Device& device, render::ModelViewer& viewer)
			: m_Device(device)
			, m_Viewer(viewer)
			, m_Cost(viewer.m_FrameCost)
			, m_Graph(viewer.m_FrameGraph)
			, m_DrawLists(viewer.m_DrawLists)
		{
		}

		render::Device& m_Device;
		render::ModelViewer& m_Viewer;
		render::ViewerFrameCost& m_Cost;
		render::FrameGraph& m_Graph;
		render::ViewerDrawLists& m_DrawLists;
		core::Vec3 m_Eye = {};
		core::Mat4 m_ViewProjection = {};
		ViewConstantsVertex m_ViewConstants = {};
		render::FrameConstantsFragment m_FrameConstants = {};
		// The opaque scene of the transmission pass as the atlas texture (SceneColorAtlas.h) and what finds a pixel in it.
		TransmissionConstants m_TransmissionConstants = {};
		ViewerPostConstants m_PostConstants = {};
		render::ShadowFit m_ShadowFit;
		bool m_HasShadow = false;
		bool m_UsesGraphMaterial = false;
		u32 m_SceneLevelCount = 0;
		u32 m_BloomLevels = 0;
		render::FrameGraphTexture m_Target;
		render::FrameGraphTexture m_ShadowTexture;
		// created by the Viewer pass: the forward passes' linear light, input of the post passes
		render::FrameGraphTexture m_HdrColor;
		// created by the Viewer pass, loaded and tested (not written) by the Transparent pass
		render::FrameGraphTexture m_ViewerDepth;
		// What glass refracts: m_HdrColor, or a copy of it with the blended surfaces behind the glass drawn in.
		render::FrameGraphTexture m_SceneBehindGlass;
		render::FrameGraphTexture m_GlassDepth; // the nearest glass of every pixel, only for m_SceneBehindGlass
		// The blurred chain of that scene: level 1 is a 13-tap downsample of the scene, each next level one of the level
		// before (Post.hlsl PSSceneDown). Every level is a texture of its own: a render pass draws into one level of one texture.
		render::FrameGraphTexture m_SceneLevels[render::SCENE_COLOR_MAX_LEVELS];
		char m_SceneNames[render::SCENE_COLOR_MAX_LEVELS][24] = {};
		render::FrameGraphTexture m_SceneAtlas;
		char m_BloomNames[2][render::VIEWER_MAX_BLOOM_LEVELS][24] = {};
		render::FrameGraphTexture m_BloomDown[render::VIEWER_MAX_BLOOM_LEVELS];
		// the last level is its own down level: nothing coarser to add
		render::FrameGraphTexture m_BloomUp[render::VIEWER_MAX_BLOOM_LEVELS];
	};

	inline f32 GetMilliseconds(f64 fromSeconds, f64 toSeconds)
	{
		return static_cast<f32>((toSeconds - fromSeconds) * 1000.0);
	}

	// Every uniform push of ViewerRender goes through these three, so ViewerFrameCost counts all of them.
	inline void PushVertexConstants(render::Device& device, render::ViewerFrameCost& cost, u32 slot, const void* data, u32 size)
	{
		render::PushVertexUniforms(device, slot, data, size);
		++cost.m_UniformPushes;
		cost.m_VertexUniformBytes += size;
	}

	inline void PushFragmentConstants
	(
		render::Device& device,
		render::ViewerFrameCost& cost,
		u32 slot,
		const void* data,
		u32 size
	)
	{
		render::PushFragmentUniforms(device, slot, data, size);
		++cost.m_UniformPushes;
		cost.m_FragmentUniformBytes += size;
	}

	// Counts one instanced draw of a batch and the triangles of all its instances.
	inline void CountBatchDraw(render::ViewerFrameCost& cost, const render::ViewerDrawBatch& batch)
	{
		constexpr u32 TRIANGLE_CORNERS = 3;
		++cost.m_DrawCalls;
		cost.m_TrianglesSubmitted += static_cast<u64>(batch.m_IndexCount / TRIANGLE_CORNERS) * batch.m_InstanceCount;
	}

	// The colour target of the picture (ModelViewer.cpp).
	[[nodiscard]] render::TextureHandle CreateViewerColorTarget(render::Device& device, u32 width, u32 height);

	// The default textures, shaders and pipelines (ModelViewerPipelines.cpp).
	void FillModelVertexLayout(render::GraphicsPipelineDesc& desc);

	void LoadViewerModelShaders
	(
		render::ModelViewer& viewer,
		render::Device& device,
		const char* shaderDirectory,
		core::Allocator allocator
	);

	void LoadViewerPostShaders
	(
		render::ModelViewer& viewer,
		render::Device& device,
		const char* shaderDirectory,
		u32 width,
		u32 height
	);

	void CreateViewerPostPipelines(render::ModelViewer& viewer, render::Device& device);

	void CreateViewerModelPipelines(render::ModelViewer& viewer, render::Device& device);

	void CreateViewerBackgroundAndDefaults(render::ModelViewer& viewer, render::Device& device);

	bool HasBehindGlassResources(const render::ModelViewer& viewer);

	void DestroyBehindGlassResources(render::ModelViewer& viewer, render::Device& device);

	void EnsureBehindGlassResources(render::ModelViewer& viewer, core::Allocator allocator);

	// The model's data (ModelViewerModel.cpp).
	bool UploadInstanceRows(render::Device& device, render::BufferHandle buffer, std::span<const render::ViewerDraw> draws);

	void ReleaseModel(render::ModelViewer& viewer);

	// The graph material (ModelViewerGraphMaterial.cpp).
	void DestroyGraphMaterialPipelines(render::Device& device, const render::GraphMaterialPipelines& pipelines);

	// The steps of ViewerRender up to the camera passes (ModelViewerPasses.cpp).
	void SetUpCamera(ViewerFrame& frame, const render::ViewerCamera& view);

	void FillFrameConstants(ViewerFrame& frame, const render::ViewerCamera& view);

	void BeginFrameGraph(ViewerFrame& frame);

	void BuildFrameDrawLists(ViewerFrame& frame, const render::ViewerCamera& view);

	void UploadFrameInstances(ViewerFrame& frame);

	void FillTransmissionConstants(ViewerFrame& frame);

	void RecordCameraPass
	(
		ViewerFrame& frame,
		const std::vector<render::ViewerDrawBatch>& batches,
		DrawPass drawPass,
		render::TextureHandle sceneTexture = {}
	);

	void AddViewerPass(ViewerFrame& frame);

	void AddTransparentPass(ViewerFrame& frame);

	// The transmission and post passes (ModelViewerPostPasses.cpp).
	void AddTransmissionPasses(ViewerFrame& frame);

	void FillPostConstants(ViewerFrame& frame, const render::ViewerCamera& view);

	void AddBloomPasses(ViewerFrame& frame);

	void AddCompositePasses(ViewerFrame& frame, bool isReadbackWanted);
} // namespace render
