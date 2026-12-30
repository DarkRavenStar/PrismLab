// Source/Render/ModelViewerPasses.cpp
// The camera set-up and the shadow, background, opaque and transparent passes of the model viewer, with what runs
// per batch when a camera pass records its draws.

#include <cmath>
#include <cstdint>
#include <cstring>
#include <vector>

#include "Cull.h" // GetTimeInSeconds

#include "Core/Assert.h"
#include "Core/Log.h"
#include "Render/ModelViewerParts.h"

namespace
{
	constexpr f32 VIEWER_CLEAR_COLOR[4] = { 0.0f, 0.0f, 0.0f, 1.0f };

	constexpr u32 VERTEX_UNIFORM_SLOT_VIEW = 0;
	constexpr u32 VERTEX_STORAGE_SLOT_INSTANCES = 0; // g_Instances of Shaders/PBR.hlsl

	constexpr u32 FRAGMENT_UNIFORM_SLOT_FRAME = 0;
	constexpr u32 FRAGMENT_UNIFORM_SLOT_MATERIAL = 1;
	// the generated material's parameter block owns slot 0
	constexpr u32 GRAPH_UNIFORM_SLOT_FRAME = 1;
	// a pass that has put no material's constants and textures in place
	constexpr u32 NO_BOUND_MATERIAL = ~0u;
	constexpr u32 SAMPLER_SLOT_SPECULAR = 5;
	constexpr u32 SAMPLER_SLOT_BRDF = 6;
	// the transmission pass's own constants
	constexpr u32 FRAGMENT_UNIFORM_SLOT_TRANSMISSION = 2;

	// Level of detail: the coarsest simplified level whose error stays under viewer.m_LodMaxErrorPixels at the draw's distance,
	// or the full mesh.
	render::ViewerIndexRange ChooseDrawRange
	(
		const render::ModelViewer& viewer,
		const render::ViewerDraw& draw,
		core::Vec3 eye,
		f32 lodPixelsPerWorldUnit
	)
	{
		if (viewer.m_UsesLods && draw.m_LodCount > 0)
		{
			const u32 level = render::SelectLODByErrors
			(
				viewer.m_LodErrors.m_Items + draw.m_FirstLod,
				draw.m_LodCount,
				draw.m_WorldScale,
				Length(draw.m_WorldCenter - eye),
				lodPixelsPerWorldUnit,
				viewer.m_LodMaxErrorPixels
			);

			if (level > 0)
			{
				const render::ViewerLODRange& range = viewer.m_LodRanges[draw.m_FirstLod + level - 1];

				return
				{
					.m_FirstIndex = range.m_FirstIndex,
					.m_IndexCount = range.m_IndexCount,
				};
			}
		}

		return { .m_FirstIndex = draw.m_FirstIndex, .m_IndexCount = draw.m_IndexCount };
	}

	// The model's two vertex streams: the vertices, and the instance buffer row of every instance of the frame's batches.
	void BindModelVertexStreams(render::Device& device, const render::ModelViewer& viewer)
	{
		const render::BufferHandle streams[] = { viewer.m_Vertices, viewer.m_InstanceIndexBuffer };
		BindVertexBuffers(device, 0, streams, 2);
	}

	// Smallest radius the camera is fitted to: a model without a size still gets a finite view.
	constexpr f32 MIN_FIT_RADIUS = 1e-6f;

	// What the shadow pass has put in place so far.
	struct ShadowPassState
	{
		bool m_IsMaskPipelineBound = false;
		bool m_IsAnyPipelineBound = false;
		u32 m_BoundMaterial = NO_BOUND_MATERIAL; // of the masked batches
	};

	// Binds the pipeline a shadow batch needs when it is not the bound one, with the pushes that belong to the bind.
	void BindShadowBatchPipeline
	(
		render::ViewerFrame& frame,
		const render::ViewConstantsVertex& shadowView,
		const render::ViewerDrawBatch& batch,
		ShadowPassState& state
	)
	{
		render::Device& device = frame.m_Device;
		const render::ModelViewer& viewer = frame.m_Viewer;
		const bool isMasked = batch.m_IsMasked;

		if (state.m_IsAnyPipelineBound && isMasked == state.m_IsMaskPipelineBound)
		{
			return;
		}

		render::BindGraphicsPipeline(device, isMasked ? viewer.m_ShadowMaskPipeline : viewer.m_ShadowPipeline);

		if (!state.m_IsAnyPipelineBound)
		{
			// Once for the pass: a push or binding lasts until the pass ends (Device.h), also across
			// pipelines.
			PushVertexConstants(device, frame.m_Cost, VERTEX_UNIFORM_SLOT_VIEW, &shadowView, sizeof shadowView);

			BindVertexStorageBuffers(device, VERTEX_STORAGE_SLOT_INSTANCES, &viewer.m_InstanceBuffer, 1);
		}

		state.m_IsMaskPipelineBound = isMasked;
		state.m_IsAnyPipelineBound = true;

		if (isMasked)
		{
			// The mask shader reads nothing from slot 0, below its material's slot; the frame data fills
			// it, once for every bind of the pipeline.
			PushFragmentConstants
			(
				device,
				frame.m_Cost,
				FRAGMENT_UNIFORM_SLOT_FRAME,
				&frame.m_FrameConstants,
				sizeof frame.m_FrameConstants
			);
		}
	}

	// What the alpha test of a depth-only pass reads: the material's base colour texture, alpha factor and cutoff.
	void BindAlphaTestMaterial(render::ViewerFrame& frame, const render::ViewerMaterial& material)
	{
		const render::ModelViewer& viewer = frame.m_Viewer;
		PushFragmentConstants
		(
			frame.m_Device,
			frame.m_Cost,
			FRAGMENT_UNIFORM_SLOT_MATERIAL,
			&material.m_Constants,
			sizeof material.m_Constants
		);

		const render::TextureHandle base = material.m_Textures[render::PBR_SLOT_BASE_COLOR];
		const render::SamplerHandle sampler = viewer.m_Samplers[material.m_Samplers[render::PBR_SLOT_BASE_COLOR]];
		BindFragmentTextures(frame.m_Device, 0, &base, &sampler, 1);
	}

	// Records the shadow casters into the shadow map: unmasked batches first, then the masked ones grouped by material.
	void RecordShadowPass(render::ViewerFrame& frame)
	{
		render::Device& device = frame.m_Device;
		const render::ModelViewer& viewer = frame.m_Viewer;
		BindIndexBuffer(device, viewer.m_Indices, viewer.m_IndexType);
		BindModelVertexStreams(device, viewer);
		render::ViewConstantsVertex shadowView = {};
		// the light is the camera of this pass
		shadowView.m_ViewProjection = frame.m_ShadowFit.m_ViewProjection;
		ShadowPassState state;

		// Unmasked batches first, then the masked ones grouped by material (BuildViewerDrawBatchesSystem).
		for (const render::ViewerDrawBatch& batch : frame.m_DrawLists.m_ShadowBatches)
		{
			BindShadowBatchPipeline(frame, shadowView, batch, state);

			if (batch.m_IsMasked && batch.m_Material != state.m_BoundMaterial)
			{
				CORE_ASSERT(batch.m_Material < viewer.m_Materials.m_Count);
				state.m_BoundMaterial = batch.m_Material;
				BindAlphaTestMaterial(frame, viewer.m_Materials[batch.m_Material]);
			}

			render::DrawIndexed
			(
				device,
				batch.m_IndexCount,
				batch.m_InstanceCount,
				batch.m_FirstIndex,
				batch.m_BaseVertex,
				batch.m_FirstInstance
			);

			CountBatchDraw(frame.m_Cost, batch);
		}
	}

	// Imports the shadow map and adds the pass that renders the casters into it.
	void AddShadowPass(render::ViewerFrame& frame)
	{
		CORE_ASSERT(frame.m_HasShadow);
		const render::ShadowFit& shadowFit = frame.m_ShadowFit;
		frame.m_ShadowTexture = ImportTexture
		(
			frame.m_Graph,
			{
				.m_DebugName = "ViewerShadowMap",
				.m_Width = shadowFit.m_Resolution,
				.m_Height = shadowFit.m_Resolution,
				.m_Format = render::TextureFormat::D16,
			},
			false,
			PackTextureHandle(frame.m_Viewer.m_ShadowMap)
		);

		AddPass
		(
			frame.m_Graph,
			"Shadow",
			[&frame](render::FrameGraphPassBuilder& builder)
			{
				render::FrameGraphAttachmentDesc depthDecl = { .m_HasClear = true };
				depthDecl.m_ClearValue.m_Value[0] = 1.0f;
				render::WriteDepthAttachment(builder, frame.m_ShadowTexture, depthDecl);
			},
			[&frame](const render::FrameGraphPassContext&)
			{
				RecordShadowPass(frame);
			}
		);
	}

	render::GraphMaterialUse GetGraphMaterialUse(const render::ModelViewer& viewer, bool usesGraphMaterial)
	{
		if (!usesGraphMaterial)
		{
			return render::GraphMaterialUse::NONE;
		}

		const bool isBlended = viewer.m_GraphPipelines.m_AlphaMode == render::AlphaMode::BLEND;

		return isBlended ? render::GraphMaterialUse::BLENDED : render::GraphMaterialUse::OPAQUE_SURFACE;
	}

	// The shadow map alone needs a sampler of the viewer; the other slots keep what `samplers` holds.
	void FillEnvironmentBindings
	(
		const render::ModelViewer& viewer,
		render::TextureHandle* bindings,
		render::SamplerHandle* samplers
	)
	{
		CORE_ASSERT(bindings != nullptr && samplers != nullptr);
		bindings[SAMPLER_SLOT_SPECULAR] = viewer.m_SpecularCube;
		bindings[SAMPLER_SLOT_BRDF] = viewer.m_BrdfLut;
		bindings[render::SAMPLER_SLOT_SHADOW] = viewer.m_ShadowMap;
		samplers[render::SAMPLER_SLOT_SHADOW] = viewer.m_ShadowSampler;
	}

	// What a camera pass records its batches with: the pass kind, its three pipelines and, for a graph material, the textures
	// every draw samples.
	struct CameraPassState
	{
		render::DrawPass m_DrawPass = render::DrawPass::OPAQUE_PASS;
		bool m_IsBlendPass = false;
		bool m_IsTransmissionPass = false;
		bool m_IsBehindGlassPass = false;
		// With a ready graph material every draw uses its pipelines (frame constants in fragment slot 1, its parameter block
		// in slot 0, material textures in samplers 0..3); otherwise the model's own materials and pipelines.
		bool m_IsGraphDraw = false;
		u32 m_FrameSlot = FRAGMENT_UNIFORM_SLOT_FRAME;
		// at PBR_SCENE_COLOR_REGISTER: the scene atlas of the transmission pass, the glass depth of the pass behind glass
		render::TextureHandle m_SceneTexture;
		render::GraphicsPipelineHandle m_SingleSided;
		render::GraphicsPipelineHandle m_Mirrored;
		render::GraphicsPipelineHandle m_DoubleSided;
		// The same three for the batches with the alpha test (ViewerDrawBatch::m_IsMasked): only the opaque pass of the model's
		// own materials has batches of them, the other passes repeat their pipelines.
		render::GraphicsPipelineHandle m_MaskedSingleSided;
		render::GraphicsPipelineHandle m_MaskedMirrored;
		render::GraphicsPipelineHandle m_MaskedDoubleSided;
		// Every draw of a graph material samples the same textures: its slots that hold one, white in the others.
		render::TextureHandle m_GraphBindings[render::VIEWER_TEXTURE_SLOT_COUNT];
		render::SamplerHandle m_GraphSamplers[render::VIEWER_TEXTURE_SLOT_COUNT] = {};
	};

	// The graph material's pipeline, or the one of the pass kind.
	render::GraphicsPipelineHandle PickPassPipeline
	(
		const CameraPassState& state,
		render::GraphicsPipelineHandle graph,
		render::GraphicsPipelineHandle transmission,
		render::GraphicsPipelineHandle blend,
		render::GraphicsPipelineHandle opaque
	)
	{
		if (state.m_IsGraphDraw)
		{
			return graph;
		}

		if (state.m_IsTransmissionPass)
		{
			return transmission;
		}

		return state.m_IsBlendPass ? blend : opaque;
	}

	// Sets the pass kind of a camera pass and the pipelines it draws with.
	void ChoosePassPipelines
	(
		const render::ModelViewer& viewer,
		bool isGraphDraw,
		render::DrawPass drawPass,
		CameraPassState& state
	)
	{
		state.m_DrawPass = drawPass;
		state.m_IsBlendPass = drawPass != render::DrawPass::OPAQUE_PASS;
		state.m_IsTransmissionPass = drawPass == render::DrawPass::TRANSMISSION;
		state.m_IsBehindGlassPass = drawPass == render::DrawPass::BLEND_BEHIND_GLASS;
		state.m_IsGraphDraw = isGraphDraw;
		state.m_SingleSided = PickPassPipeline
		(
			state,
			viewer.m_GraphPipelines.m_Pipeline,
			viewer.m_TransmissionPipeline,
			viewer.m_BlendPipeline,
			viewer.m_ModelPipeline
		);

		state.m_Mirrored = PickPassPipeline
		(
			state,
			viewer.m_GraphPipelineMirrored,
			viewer.m_TransmissionPipelineMirrored,
			viewer.m_BlendPipelineMirrored,
			viewer.m_ModelPipelineMirrored
		);

		state.m_DoubleSided = viewer.m_ModelPipelineDoubleSided;

		if (state.m_IsTransmissionPass)
		{
			state.m_DoubleSided = viewer.m_TransmissionPipelineDoubleSided;
		}
		else if (state.m_IsBlendPass)
		{
			state.m_DoubleSided = viewer.m_BlendPipelineDoubleSided;
		}

		if (isGraphDraw)
		{
			state.m_DoubleSided = viewer.m_GraphPipelineDoubleSided;
		}

		if (state.m_IsBehindGlassPass || drawPass == render::DrawPass::GLASS_DEPTH)
		{
			// A graph material replaces the glass too, so these passes never draw one.
			CORE_ASSERT(!isGraphDraw);
			state.m_SingleSided = state.m_IsBehindGlassPass ? viewer.m_BehindGlassPipeline : viewer.m_GlassDepthPipeline;
			state.m_Mirrored = state.m_SingleSided;
			state.m_DoubleSided = state.m_SingleSided;
		}

		const bool hasMaskedPipelines = drawPass == render::DrawPass::OPAQUE_PASS && !isGraphDraw;
		state.m_MaskedSingleSided = hasMaskedPipelines ? viewer.m_MaskedPipeline : state.m_SingleSided;
		state.m_MaskedMirrored = hasMaskedPipelines ? viewer.m_MaskedPipelineMirrored : state.m_Mirrored;
		state.m_MaskedDoubleSided = hasMaskedPipelines ? viewer.m_MaskedPipelineDoubleSided : state.m_DoubleSided;
		state.m_FrameSlot = isGraphDraw ? GRAPH_UNIFORM_SLOT_FRAME : FRAGMENT_UNIFORM_SLOT_FRAME;
	}

	// The textures a graph material's draws sample: the slots that hold a texture, white in the others, plus the environment.
	void FillGraphMaterialBindings(render::Device& device, const render::ModelViewer& viewer, CameraPassState& state)
	{
		for (u32 slot = 0; slot < render::PBR_CORE_TEXTURE_COUNT; ++slot)
		{
			const bool isGraphSlot = slot < render::MATERIAL_TEXTURE_SLOT_COUNT;
			bool hasTexture = false;

			if (isGraphSlot)
			{
				hasTexture = core::FindHandlePoolItem(device.m_Textures, viewer.m_GraphTextures[slot]) != nullptr;
			}

			state.m_GraphBindings[slot] = hasTexture ? viewer.m_GraphTextures[slot] : viewer.m_DefaultWhite;
		}

		FillEnvironmentBindings(viewer, state.m_GraphBindings, state.m_GraphSamplers);
	}

	// The start of a camera pass: its buffers, its first pipeline and, for the blend pass, the camera.
	void BeginCameraPass
	(
		render::ViewerFrame& frame,
		render::DrawPass drawPass,
		render::TextureHandle sceneTexture,
		CameraPassState& state
	)
	{
		render::Device& device = frame.m_Device;
		const render::ModelViewer& viewer = frame.m_Viewer;
		BindIndexBuffer(device, viewer.m_Indices, viewer.m_IndexType);
		BindModelVertexStreams(device, viewer);
		ChoosePassPipelines(viewer, frame.m_UsesGraphMaterial, drawPass, state);
		state.m_SceneTexture = sceneTexture;

		if (state.m_IsGraphDraw)
		{
			FillGraphMaterialBindings(device, viewer, state);
		}

		render::BindGraphicsPipeline(device, state.m_SingleSided);
		BindVertexStorageBuffers(device, VERTEX_STORAGE_SLOT_INSTANCES, &viewer.m_InstanceBuffer, 1);

		if (state.m_IsBlendPass)
		{
			// The background pushed the camera for the opaque draws; this pass does not count on being merged with theirs.
			PushVertexConstants
			(
				device,
				frame.m_Cost,
				VERTEX_UNIFORM_SLOT_VIEW,
				&frame.m_ViewConstants,
				sizeof frame.m_ViewConstants
			);
		}
	}

	// The pipeline of a batch's variant, with or without the alpha test.
	render::GraphicsPipelineHandle WantedPipeline
	(
		const CameraPassState& state,
		render::ViewerPipelineVariant variant,
		bool isMasked
	)
	{
		if (variant == render::ViewerPipelineVariant::DOUBLE_SIDED)
		{
			return isMasked ? state.m_MaskedDoubleSided : state.m_DoubleSided;
		}

		if (variant == render::ViewerPipelineVariant::MIRRORED)
		{
			return isMasked ? state.m_MaskedMirrored : state.m_Mirrored;
		}

		return isMasked ? state.m_MaskedSingleSided : state.m_SingleSided;
	}

	// The pushes and bindings that go with a pipeline bind: the frame data, the transmission data, the graph material.
	void PushPipelineBindData(render::ViewerFrame& frame, const CameraPassState& state, render::ViewerPipelineVariant variant)
	{
		render::Device& device = frame.m_Device;
		const bool drawsBothSides = variant == render::ViewerPipelineVariant::DOUBLE_SIDED;
		frame.m_FrameConstants.m_LightInfo[3] = state.m_IsGraphDraw && drawsBothSides ? 1.0f : 0.0f; // read by PSGraph
		PushFragmentConstants(device, frame.m_Cost, state.m_FrameSlot, &frame.m_FrameConstants, sizeof frame.m_FrameConstants);

		if (state.m_IsTransmissionPass)
		{
			PushFragmentConstants
			(
				device,
				frame.m_Cost,
				FRAGMENT_UNIFORM_SLOT_TRANSMISSION,
				&frame.m_TransmissionConstants,
				sizeof frame.m_TransmissionConstants
			);
		}

		if (state.m_IsGraphDraw)
		{
			const std::vector<f32>& parameters = frame.m_Viewer.m_GraphCompile.m_Parameters;
			PushFragmentConstants
			(
				device,
				frame.m_Cost,
				0,
				parameters.data(),
				static_cast<u32>(parameters.size() * sizeof(f32))
			);

			BindFragmentTextures(device, 0, state.m_GraphBindings, state.m_GraphSamplers, render::VIEWER_TEXTURE_SLOT_COUNT);
		}
	}

	// A model material's constants, its textures with their own samplers, the environment, in the transmission pass the opaque
	// scene and in the pass behind glass the depth of the glass.
	void BindModelMaterial(render::ViewerFrame& frame, const CameraPassState& state, const render::ViewerMaterial& material)
	{
		render::Device& device = frame.m_Device;
		const render::ModelViewer& viewer = frame.m_Viewer;
		PushFragmentConstants
		(
			device,
			frame.m_Cost,
			FRAGMENT_UNIFORM_SLOT_MATERIAL,
			&material.m_Constants,
			sizeof material.m_Constants
		);

		render::TextureHandle bindings[render::PBR_TRANSMISSION_SAMPLER_COUNT];
		// an empty one: the texture's own sampler
		render::SamplerHandle samplers[render::PBR_TRANSMISSION_SAMPLER_COUNT] = {};

		for (u32 slot = 0; slot < render::PBR_TEXTURE_SLOT_COUNT; ++slot)
		{
			bindings[render::PBRRegisterOfSlot(slot)] = material.m_Textures[slot];
			samplers[render::PBRRegisterOfSlot(slot)] = viewer.m_Samplers[material.m_Samplers[slot]];
		}

		FillEnvironmentBindings(viewer, bindings, samplers);

		const bool hasSceneTexture = state.m_IsTransmissionPass || state.m_IsBehindGlassPass;

		if (hasSceneTexture)
		{
			bindings[render::PBR_SCENE_COLOR_REGISTER] = state.m_SceneTexture;
			samplers[render::PBR_SCENE_COLOR_REGISTER] =
				state.m_IsBehindGlassPass ? viewer.m_GlassDepthSampler : viewer.m_PostSampler;
		}

		BindFragmentTextures
		(
			device,
			0,
			bindings,
			samplers,
			hasSceneTexture ? render::PBR_TRANSMISSION_SAMPLER_COUNT : render::PBR_MODEL_SAMPLER_COUNT
		);
	}

	void BindBatchMaterial
	(
		render::ViewerFrame& frame,
		const CameraPassState& state,
		render::DrawPass drawPass,
		const render::ViewerMaterial& material
	)
	{
		if (drawPass == render::DrawPass::GLASS_DEPTH)
		{
			BindAlphaTestMaterial(frame, material);

			return;
		}

		BindModelMaterial(frame, state, material);
	}

	// The environment as the background: one triangle over the whole target, no depth.
	void RecordBackground(render::ViewerFrame& frame)
	{
		render::Device& device = frame.m_Device;
		const render::ModelViewer& viewer = frame.m_Viewer;
		render::TextureHandle bindings[render::VIEWER_TEXTURE_SLOT_COUNT];

		for (u32 slot = 0; slot < render::VIEWER_TEXTURE_SLOT_COUNT; ++slot)
		{
			bindings[slot] = viewer.m_DefaultWhite;
		}

		render::SamplerHandle samplers[render::VIEWER_TEXTURE_SLOT_COUNT] = {};
		FillEnvironmentBindings(viewer, bindings, samplers);

		if (!core::IsNullHandle(viewer.m_BackgroundCube))
		{
			// the backdrop's own, larger, unfiltered cube
			bindings[SAMPLER_SLOT_SPECULAR] = viewer.m_BackgroundCube;
		}

		render::BindGraphicsPipeline(device, viewer.m_BackgroundPipeline);
		// Uniforms are pushed after the pipeline they belong to is bound (SDL checks the slots against the pipeline).
		PushVertexConstants
		(
			device,
			frame.m_Cost,
			VERTEX_UNIFORM_SLOT_VIEW,
			&frame.m_ViewConstants,
			sizeof frame.m_ViewConstants
		);

		PushFragmentConstants
		(
			device,
			frame.m_Cost,
			FRAGMENT_UNIFORM_SLOT_FRAME,
			&frame.m_FrameConstants,
			sizeof frame.m_FrameConstants
		);

		BindFragmentTextures(device, 0, bindings, samplers, render::VIEWER_TEXTURE_SLOT_COUNT);
		Draw(device, 3, 1, 0, 0);
		++frame.m_Cost.m_DrawCalls;
		++frame.m_Cost.m_TrianglesSubmitted;
	}

	// Declares what the Viewer pass reads and creates: the HDR colour and the depth, both cleared.
	void DeclareViewerPass(render::ViewerFrame& frame, render::FrameGraphPassBuilder& builder)
	{
		const render::ModelViewer& viewer = frame.m_Viewer;

		if (frame.m_HasShadow)
		{
			SampleTexture(builder, frame.m_ShadowTexture);
		}

		render::FrameGraphAttachmentDesc colorDecl = { .m_HasClear = true };

		for (u32 c = 0; c < 4; ++c)
		{
			colorDecl.m_ClearValue.m_Value[c] = VIEWER_CLEAR_COLOR[c];
		}

		frame.m_HdrColor = CreateTransientTexture
		(
			builder,
			{
				.m_DebugName = "ViewerHdr",
				.m_Width = viewer.m_Width,
				.m_Height = viewer.m_Height,
				.m_Format = viewer.m_HdrFormat,
			}
		);

		WriteColorAttachment(builder, frame.m_HdrColor, colorDecl);
		frame.m_ViewerDepth = CreateTransientTexture
		(
			builder,
			{
				.m_DebugName = "ViewerDepth",
				.m_Width = viewer.m_Width,
				.m_Height = viewer.m_Height,
				.m_Format = render::ChooseSceneDepthFormat(frame.m_Device.m_Capabilities),
			}
		);

		render::FrameGraphAttachmentDesc depthDecl = { .m_HasClear = true };
		depthDecl.m_ClearValue.m_Value[0] = 1.0f;
		render::WriteDepthAttachment(builder, frame.m_ViewerDepth, depthDecl);
	}
} // namespace

namespace render
{
	// Orbit camera: looks at the centre of the model's bounding sphere from a distance that fits it. Sets the eye, the
	// view-projection matrix and the vertex constants of the camera.
	void SetUpCamera(ViewerFrame& frame, const render::ViewerCamera& view)
	{
		const render::ModelViewer& viewer = frame.m_Viewer;
		CORE_ASSERT_MESSAGE(viewer.m_Width != 0 && viewer.m_Height != 0, "the viewer picture has no size");

		const f32 radius = std::fmax(viewer.m_BoundingSphere.m_Radius, MIN_FIT_RADIUS);
		const f32 grownExtent = core::Length(viewer.m_GrownBoundingSphere.m_Center - viewer.m_BoundingSphere.m_Center) +
			viewer.m_GrownBoundingSphere.m_Radius;
		const f32 aspect = static_cast<f32>(viewer.m_Width) / static_cast<f32>(viewer.m_Height);
		const f32 halfHeightAngle = view.m_FieldOfView * 0.5f;
		// a picture higher than wide sees less from side to side than from top to bottom
		const f32 fitAngle = aspect < 1.0f ? std::atan(std::tan(halfHeightAngle) * aspect) : halfHeightAngle;
		const f32 distance = radius / std::sin(fitAngle) * render::VIEWER_FIT_MARGIN * view.m_DistanceScale;
		const core::Vec3 orbitCenter = viewer.m_BoundingSphere.m_Center;
		const core::Vec3 eye = orbitCenter +
			core::Vec3
			{
				.x = std::cos(view.m_Pitch) * std::sin(view.m_Yaw),
				.y = std::sin(view.m_Pitch),
				.z = std::cos(view.m_Pitch) * std::cos(view.m_Yaw),
			} * distance;
		const core::Mat4 viewProjection = Multiply
		(
			core::Perspective
			(
				view.m_FieldOfView,
				aspect,
				std::fmax(distance - std::fmax(radius * 2.0f, grownExtent), radius * 0.05f),
				distance + std::fmax(radius * 4.0f, grownExtent)
			),
			LookAt
			(
				eye,
				orbitCenter,
				{
					.x = 0.0f,
					.y = 1.0f,
					.z = 0.0f,
				}
			)
		);

		frame.m_Eye = eye;
		frame.m_ViewProjection = viewProjection;
		frame.m_ViewConstants.m_ViewProjection = viewProjection;
		frame.m_ViewConstants.m_InverseViewProjection = render::InvertMatrix(viewProjection);
	}

	// The fragment constants of the frame: camera, exposure, irradiance, direct lights, and the shadow of the first
	// shadow-casting directional light (also sets whether the frame has a shadow).
	void FillFrameConstants(ViewerFrame& frame, const render::ViewerCamera& view)
	{
		render::ModelViewer& viewer = frame.m_Viewer;
		CORE_ASSERT_MESSAGE(viewer.m_SpecularMipCount >= 1, "the environment has no specular mip");

		render::FrameConstantsFragment& frameConstants = frame.m_FrameConstants;
		frameConstants.m_CameraPosition[0] = frame.m_Eye.x;
		frameConstants.m_CameraPosition[1] = frame.m_Eye.y;
		frameConstants.m_CameraPosition[2] = frame.m_Eye.z;
		std::memcpy(frameConstants.m_Sh, viewer.m_ShIrradiance, sizeof frameConstants.m_Sh);
		frameConstants.m_ExposureAndSpecularMip[0] = view.m_Exposure;
		frameConstants.m_ExposureAndSpecularMip[1] = static_cast<f32>(viewer.m_SpecularMipCount - 1);

		frameConstants.m_ExposureAndSpecularMip[2] = view.m_EnvironmentRotation;
		frameConstants.m_ExposureAndSpecularMip[3] = view.m_BackgroundPeak;
		// Direct lights and the shadow map of the first shadow-casting directional light.
		render::ShaderLights lights;
		render::PackLights(viewer.m_Lights, lights);
		std::memcpy(frameConstants.m_Lights, lights.m_Lights, sizeof frameConstants.m_Lights);
		frameConstants.m_LightInfo[0] = static_cast<f32>(lights.m_Count);
		frameConstants.m_LightInfo[1] = static_cast<f32>(viewer.m_Shadow.m_PcfRadius);
		frameConstants.m_LightInfo[2] =
			std::fmin(render::MIN_LIGHT_DISTANCE, viewer.m_BoundingSphere.m_Radius * render::MIN_LIGHT_DISTANCE_RADII);

		render::ShadowFit shadowFit;

		if (viewer.m_Shadow.m_IsEnabled)
		{
			if (const render::LightRecord* caster = render::FindLight(viewer.m_Lights, lights.m_ShadowCaster))
			{
				shadowFit = render::FitDirectionalShadow
				(
					caster->m_Direction,
					viewer.m_GrownBoundingSphere,
					viewer.m_Shadow.m_Resolution
				);
			}
		}

		frame.m_ShadowFit = shadowFit;
		frame.m_HasShadow = shadowFit.m_Resolution != 0;

		if (frame.m_HasShadow)
		{
			frameConstants.m_ShadowViewProjection = shadowFit.m_ViewProjection;
			frameConstants.m_ShadowParameters[0] = ShadowDepthBias(viewer.m_Shadow.m_DepthBiasTexels, shadowFit);

			frameConstants.m_ShadowParameters[1] = viewer.m_Shadow.m_NormalBiasTexels * shadowFit.m_WorldUnitsPerTexel;
			frameConstants.m_ShadowParameters[2] = 1.0f / static_cast<f32>(shadowFit.m_Resolution);

			frameConstants.m_ShadowParameters[3] = 1.0f;
		}
	}

	// Resets the frame graph, imports the colour target as its output and adds the shadow pass when the frame has a shadow.
	void BeginFrameGraph(ViewerFrame& frame)
	{
		const render::ModelViewer& viewer = frame.m_Viewer;
		ResetFrameGraph(frame.m_Graph);
		frame.m_Target = ImportTexture
		(
			frame.m_Graph,
			{
				.m_DebugName = "ViewerColor",
				.m_Width = viewer.m_Width,
				.m_Height = viewer.m_Height,
				.m_Format = render::TextureFormat::RGBA8,
			},
			false,
			PackTextureHandle(viewer.m_ColorTarget)
		);

		MarkOutput(frame.m_Graph, frame.m_Target);

		if (frame.m_HasShadow)
		{
			AddShadowPass(frame);
		}
	}

	// Lists the draws the camera sees, picks the level of detail of each, and builds the instanced batches of the passes.
	void BuildFrameDrawLists(ViewerFrame& frame, const render::ViewerCamera& view)
	{
		const render::ModelViewer& viewer = frame.m_Viewer;
		// Pixels one world unit covers at distance 1, for the level of detail choice.
		const f32 lodPixelsPerWorldUnit = static_cast<f32>(viewer.m_Height) / (2.0f * std::tan(view.m_FieldOfView * 0.5f));

		const f64 drawListStart = render::GetTimeInSeconds();
		const core::Frustum cameraFrustum = core::ExtractFrustum(frame.m_ViewProjection);
		render::ViewerDrawLists& drawLists = frame.m_DrawLists;
		const render::GraphMaterialUse graphMaterialUse = GetGraphMaterialUse(viewer, frame.m_UsesGraphMaterial);
		BuildViewerDrawListsSystem
		(
			drawLists,
			core::AsSpan(viewer.m_Draws),
			core::AsSpan(viewer.m_Materials),
			graphMaterialUse,
			frame.m_Eye,
			&cameraFrustum
		);

		// The level of detail of every listed draw, then the instanced batches of the three passes.
		drawLists.m_DrawRanges.resize(static_cast<size_t>(viewer.m_Draws.m_Count));

		for (const std::vector<u32>* order :
			 { &drawLists.m_OpaqueDraws, &drawLists.m_TransmissionDraws, &drawLists.m_BlendDraws })
		{
			for (const u32 drawIndex : *order)
			{
				CORE_ASSERT(drawIndex < viewer.m_Draws.m_Count);
				drawLists.m_DrawRanges[drawIndex] =
					ChooseDrawRange(viewer, viewer.m_Draws[drawIndex], frame.m_Eye, lodPixelsPerWorldUnit);
			}
		}

		BuildViewerDrawBatchesSystem
		(
			drawLists,
			core::AsSpan(viewer.m_Draws),
			core::AsSpan(viewer.m_Materials),
			graphMaterialUse,
			frame.m_HasShadow
		);

		ListBlendBatchesBehindGlass(drawLists, core::AsSpan(viewer.m_Draws), frame.m_Eye);
		frame.m_Cost.m_DrawListMs = GetMilliseconds(drawListStart, render::GetTimeInSeconds());
	}

	// The frame's instance rows go into the upload ring now and reach the GPU in one copy pass before the graph runs
	// (FlushUploads in FinishFrame). The transforms go again only after ViewerSetInstanceTransforms changed them.
	void UploadFrameInstances(ViewerFrame& frame)
	{
		render::ModelViewer& viewer = frame.m_Viewer;
		render::Device& device = frame.m_Device;

		if (viewer.m_IsInstanceBufferDirty)
		{
			if (UploadInstanceRows(device, viewer.m_InstanceBuffer, core::AsSpan(viewer.m_Draws)))
			{
				viewer.m_IsInstanceBufferDirty = false;
			}
			else
			{
				CORE_LOG_ERROR("render: the instance transforms could not be uploaded, this frame draws stale ones");
			}
		}

		const render::ViewerDrawLists& drawLists = frame.m_DrawLists;
		// the buffer holds INSTANCE_INDICES_PER_DRAW indices per draw (a camera list and the shadow list)
		CORE_ASSERT(drawLists.m_InstanceIndices.size() <= viewer.m_Draws.m_Count * INSTANCE_INDICES_PER_DRAW);
		const u32 instanceIndexBytes = static_cast<u32>(drawLists.m_InstanceIndices.size() * sizeof(u32));

		if (instanceIndexBytes == 0)
		{
			return;
		}

		const bool isUploaded =
			UploadToBuffer(device, viewer.m_InstanceIndexBuffer, 0, drawLists.m_InstanceIndices.data(), instanceIndexBytes);

		if (!isUploaded)
		{
			CORE_LOG_ERROR("render: the instance index list could not be uploaded, this frame draws stale instances");
		}
	}

	// The opaque scene of the transmission pass as the atlas texture (SceneColorAtlas.h) and what finds a pixel in it.
	void FillTransmissionConstants(ViewerFrame& frame)
	{
		const render::ModelViewer& viewer = frame.m_Viewer;
		frame.m_SceneLevelCount = render::SceneColorLevelCount(viewer.m_Width, viewer.m_Height);
		TransmissionConstants& constants = frame.m_TransmissionConstants;
		constants.m_ViewProjection = frame.m_ViewProjection;
		constants.m_Picture[0] = static_cast<f32>(viewer.m_Width);
		constants.m_Picture[1] = static_cast<f32>(viewer.m_Height);
		constants.m_Picture[2] = static_cast<f32>(frame.m_SceneLevelCount);
	}

	// Records the batches of a camera pass: model materials or the graph material.
	// A model material is constants and PBR_TEXTURE_SLOT_COUNT textures with their own samplers.
	//
	// How often each thing is pushed or bound:
	//   - The camera once per pass. The background's push serves the opaque draws.
	//   - The frame data once per pipeline bind.
	//   - A model material only when a batch has another one than the batch before.
	//   - The graph material's textures once.
	//   - The instance transforms come from the instance buffer, bound once.
	//
	// Why a batch may skip:
	//   - Pushes and bindings last until the render pass ends (Device.h), also across a pipeline change.
	//   - So what a batch skips is still in place.
	void RecordCameraPass
	(
		ViewerFrame& frame,
		const std::vector<render::ViewerDrawBatch>& batches,
		DrawPass drawPass,
		render::TextureHandle sceneTexture
	)
	{
		render::Device& device = frame.m_Device;
		const render::ModelViewer& viewer = frame.m_Viewer;
		// the camera is pushed again: the pass stands alone
		CameraPassState state;
		BeginCameraPass(frame, drawPass, sceneTexture, state);
		render::GraphicsPipelineHandle boundPipeline = state.m_SingleSided;
		bool pipelineChanged = true;
		u32 boundMaterial = NO_BOUND_MATERIAL;

		for (const render::ViewerDrawBatch& batch : batches)
		{
			CORE_ASSERT(batch.m_Material < viewer.m_Materials.m_Count);
			const render::ViewerMaterial& material = viewer.m_Materials[batch.m_Material];
			const render::GraphicsPipelineHandle wantedPipeline = WantedPipeline(state, batch.m_Variant, batch.m_IsMasked);

			if (wantedPipeline != boundPipeline)
			{
				boundPipeline = wantedPipeline;
				render::BindGraphicsPipeline(device, boundPipeline);
				pipelineChanged = true;
			}

			if (pipelineChanged)
			{
				PushPipelineBindData(frame, state, batch.m_Variant);
				pipelineChanged = false;
			}

			if (!state.m_IsGraphDraw && batch.m_Material != boundMaterial)
			{
				boundMaterial = batch.m_Material;
				BindBatchMaterial(frame, state, drawPass, material);
			}

			render::DrawIndexed
			(
				device,
				batch.m_IndexCount,
				batch.m_InstanceCount,
				batch.m_FirstIndex,
				batch.m_BaseVertex,
				batch.m_FirstInstance
			);

			CountBatchDraw(frame.m_Cost, batch);
		}
	}

	// The Viewer pass: the background, then the opaque and alpha-masked instances.
	void AddViewerPass(ViewerFrame& frame)
	{
		AddPass
		(
			frame.m_Graph,
			"Viewer",
			[&frame](render::FrameGraphPassBuilder& builder)
			{
				DeclareViewerPass(frame, builder);
			},
			[&frame](const render::FrameGraphPassContext&)
			{
				// 1. The environment as the background: one triangle over the whole target, no depth.
				RecordBackground(frame);
				// 2. The opaque and alpha-masked instances: one instanced draw per batch.
				RecordCameraPass(frame, frame.m_DrawLists.m_OpaqueBatches, DrawPass::OPAQUE_PASS);
			}
		);
	}

	// The transparent pass: same colour and depth attachments, loaded; it only reads the depth the opaque and transmission
	// passes wrote (the model's blend pipelines write none), so a blended surface behind glass is not drawn again: the glass
	// shows it already (AddSceneBehindGlassPasses). The compiler merges it into the Viewer render pass.
	void AddTransparentPass(ViewerFrame& frame)
	{
		AddPass
		(
			frame.m_Graph,
			"Transparent",
			[&frame](render::FrameGraphPassBuilder& builder)
			{
				if (frame.m_HasShadow)
				{
					SampleTexture(builder, frame.m_ShadowTexture);
				}

				WriteColorAttachment(builder, frame.m_HdrColor, { .m_KeepsContents = true });
				render::WriteDepthAttachment(builder, frame.m_ViewerDepth, { .m_KeepsContents = true });
			},
			[&frame](const render::FrameGraphPassContext&)
			{
				RecordCameraPass(frame, frame.m_DrawLists.m_BlendBatches, DrawPass::BLEND);
			}
		);
	}
} // namespace render
