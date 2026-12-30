// Source/Render/ModelViewerPipelines.cpp
// Loads the model viewer's shaders and makes its pipelines, samplers, shadow map and default textures, also those
// of the pass behind glass.

#include <cstddef>
#include <cstdint>

#include "PackedVertex.h"
#include "ShaderBlobs.h"

#include "Core/Log.h"
#include "Render/ModelViewerParts.h"

namespace
{
	// view constants; the instance transforms are in the instance buffer
	constexpr u32 VERTEX_UNIFORM_COUNT_MODEL = 1;

	constexpr u32 VERTEX_STORAGE_COUNT_MODEL = 1;

	// the per-instance stream of rows of the instance buffer
	constexpr u32 VERTEX_SLOT_INSTANCE_INDEX = 1;

	// VertexInput.instanceIndex (TEXCOORD5) of Shaders/PBR.hlsl
	constexpr u32 VERTEX_LOCATION_INSTANCE_INDEX = 5;

	// t8
	constexpr u32 SAMPLER_SLOT_FIRST_EXTENSION =
		render::PBR_ENVIRONMENT_FIRST_REGISTER + render::PBR_ENVIRONMENT_REGISTER_COUNT;
	static_assert(render::PBRRegisterOfSlot(render::PBR_SLOT_SPECULAR) == SAMPLER_SLOT_FIRST_EXTENSION);
	static_assert(render::PBRRegisterOfSlot(render::PBR_SLOT_SHEEN) + 1 == render::PBR_MODEL_SAMPLER_COUNT);

	constexpr u32 FRAGMENT_UNIFORM_COUNT_MODEL = 2; // frame constants, material constants

	constexpr u32 FRAGMENT_UNIFORM_COUNT_TRANSMISSION = 3;

	constexpr u32 VERTEX_LOCATION_SECOND_UV = 3;
	constexpr u32 VERTEX_LOCATION_TANGENT = 4;

	[[nodiscard]] render::ShaderHandle LoadShader
	(
		render::Device& device,
		core::Allocator allocator,
		const char* directory,
		const char* entry,
		render::ShaderStage stage,
		u32 uniforms,
		u32 samplers,
		u32 storageBuffers = 0,
		const char* shaderFile = "PBR"
	)
	{
		return render::CreateShaderFromBlobs
		(
			device,
			allocator,
			directory,
			shaderFile,
			entry,
			{
				.m_Stage = stage,
				.m_StorageBufferCount = storageBuffers,
				.m_UniformBufferCount = uniforms,
				.m_SamplerCount = samplers,
			}
		);
	}

	// A 1 x 1 texture of one colour; its pixel is uploaded by ViewerSetModel (uploads need a frame, creation does not have one).
	render::TextureHandle CreateSolidTexture(render::ModelViewer& viewer, const char* name)
	{
		return CreateTexture
		(
			*viewer.m_Device,
			{
				.m_DebugName = name,
				.m_Width = 1,
				.m_Height = 1,
				.m_Format = render::TextureFormat::RGBA8,
				.m_IsSampledOnly = true,
			}
		);
	}
} // namespace

namespace render
{
	// The vertex layout of every pipeline that uses VSModel / VSShadow / VSShadowMask: one stream of PackedVertex and one
	// per-instance stream of instance buffer rows, the attributes at the locations of VertexInput in Shaders/PBR.hlsl.
	void FillModelVertexLayout(render::GraphicsPipelineDesc& desc)
	{
		desc.m_Slots[0] = { .m_Stride = sizeof(render::PackedVertex), .m_IsPerInstance = false };
		desc.m_Slots[VERTEX_SLOT_INSTANCE_INDEX] =
		{
			.m_Stride = INSTANCE_INDEX_STRIDE,
			.m_IsPerInstance = true,
		};

		desc.m_SlotCount = 2;
		desc.m_Attributes[0] =
		{
			.m_Location = 0,
			.m_Slot = 0,
			.m_Format = render::VertexFormat::FLOAT3,
			.m_Offset = offsetof(render::PackedVertex, m_Position),
		};

		desc.m_Attributes[1] =
		{
			.m_Location = 1,
			.m_Slot = 0,
			.m_Format = render::VertexFormat::SHORT2_NORM,
			.m_Offset = offsetof(render::PackedVertex, m_Normal),
		};

		desc.m_Attributes[2] =
		{
			.m_Location = 2,
			.m_Slot = 0,
			.m_Format = render::VertexFormat::HALF2,
			.m_Offset = offsetof(render::PackedVertex, m_Uv0),
		};

		desc.m_Attributes[3] =
		{
			.m_Location = VERTEX_LOCATION_SECOND_UV,
			.m_Slot = 0,
			.m_Format = render::VertexFormat::HALF2,
			.m_Offset = offsetof(render::PackedVertex, m_Uv1),
		};

		desc.m_Attributes[4] =
		{
			.m_Location = VERTEX_LOCATION_TANGENT,
			.m_Slot = 0,
			.m_Format = render::VertexFormat::SHORT2_NORM,
			.m_Offset = offsetof(render::PackedVertex, m_Tangent),
		};

		desc.m_Attributes[5] =
		{
			.m_Location = VERTEX_LOCATION_INSTANCE_INDEX,
			.m_Slot = VERTEX_SLOT_INSTANCE_INDEX,
			.m_Format = render::VertexFormat::UINT1,
			.m_Offset = 0,
		};

		desc.m_AttributeCount = 6;
	}

	void LoadViewerModelShaders
	(
		render::ModelViewer& viewer,
		render::Device& device,
		const char* shaderDirectory,
		core::Allocator allocator
	)
	{
		viewer.m_ModelVertexShader = LoadShader
		(
			device,
			allocator,
			shaderDirectory,
			"VSModel",
			render::ShaderStage::VERTEX,
			VERTEX_UNIFORM_COUNT_MODEL,
			0,
			VERTEX_STORAGE_COUNT_MODEL
		);

		viewer.m_ModelFragment = LoadShader
		(
			device,
			allocator,
			shaderDirectory,
			"PSModel",
			render::ShaderStage::FRAGMENT,
			FRAGMENT_UNIFORM_COUNT_MODEL,
			render::PBR_MODEL_SAMPLER_COUNT
		);

		viewer.m_MaskedFragment = LoadShader
		(
			device,
			allocator,
			shaderDirectory,
			"PSModelMasked",
			render::ShaderStage::FRAGMENT,
			FRAGMENT_UNIFORM_COUNT_MODEL,
			render::PBR_MODEL_SAMPLER_COUNT
		);

		viewer.m_TransmissionFragment = LoadShader
		(
			device,
			allocator,
			shaderDirectory,
			"PSModelTransmission",
			render::ShaderStage::FRAGMENT,
			FRAGMENT_UNIFORM_COUNT_TRANSMISSION,
			render::PBR_TRANSMISSION_SAMPLER_COUNT
		);

		viewer.m_Lights = CreateLightTable(MAX_LIGHTS, allocator);
		viewer.m_ShadowVertexShader = LoadShader
		(
			device,
			allocator,
			shaderDirectory,
			"VSShadow",
			render::ShaderStage::VERTEX,
			VERTEX_UNIFORM_COUNT_MODEL,
			0,
			VERTEX_STORAGE_COUNT_MODEL
		);

		viewer.m_ShadowFragmentShader =
			LoadShader(device, allocator, shaderDirectory, "PSShadow", render::ShaderStage::FRAGMENT, 0, 0);

		viewer.m_ShadowMaskVertexShader = LoadShader
		(
			device,
			allocator,
			shaderDirectory,
			"VSShadowMask",
			render::ShaderStage::VERTEX,
			VERTEX_UNIFORM_COUNT_MODEL,
			0,
			VERTEX_STORAGE_COUNT_MODEL
		);

		viewer.m_ShadowMaskFragmentShader = LoadShader
		(
			device,
			allocator,
			shaderDirectory,
			"PSShadowMask",
			render::ShaderStage::FRAGMENT,
			FRAGMENT_UNIFORM_COUNT_MODEL,
			1
		);

		viewer.m_BackgroundVertex =
			LoadShader(device, allocator, shaderDirectory, "VSBackground", render::ShaderStage::VERTEX, 1, 0);

		viewer.m_BackgroundFragment = LoadShader
		(
			device,
			allocator,
			shaderDirectory,
			"PSBackground",
			render::ShaderStage::FRAGMENT,
			1,
			render::VIEWER_TEXTURE_SLOT_COUNT
		);
	}

	void LoadViewerPostShaders
	(
		render::ModelViewer& viewer,
		render::Device& device,
		const char* shaderDirectory,
		u32 width,
		u32 height
	)
	{
		const core::Allocator allocator = viewer.m_Allocator;

		viewer.m_ColorTarget = CreateViewerColorTarget(device, width, height);
		viewer.m_PostVertexShader =
			LoadShader(device, allocator, shaderDirectory, "VSPost", render::ShaderStage::VERTEX, 0, 0, 0, "Post");

		viewer.m_BloomBrightFragment =
			LoadShader(device, allocator, shaderDirectory, "PSBloomBright", render::ShaderStage::FRAGMENT, 1, 1, 0, "Post");

		viewer.m_BloomDownFragment =
			LoadShader(device, allocator, shaderDirectory, "PSBloomDown", render::ShaderStage::FRAGMENT, 1, 1, 0, "Post");

		viewer.m_BloomUpFragment =
			LoadShader(device, allocator, shaderDirectory, "PSBloomUp", render::ShaderStage::FRAGMENT, 1, 2, 0, "Post");

		viewer.m_CompositeFragment =
			LoadShader(device, allocator, shaderDirectory, "PSComposite", render::ShaderStage::FRAGMENT, 1, 2, 0, "Post");

		viewer.m_SceneDownFragment =
			LoadShader(device, allocator, shaderDirectory, "PSSceneDown", render::ShaderStage::FRAGMENT, 1, 1, 0, "Post");

		viewer.m_SceneAtlasFragment = LoadShader
		(
			device,
			allocator,
			shaderDirectory,
			"PSSceneAtlas",
			render::ShaderStage::FRAGMENT,
			1,
			SCENE_ATLAS_SAMPLER_COUNT,
			0,
			"Post"
		);
	}

	void CreateViewerPostPipelines(render::ModelViewer& viewer, render::Device& device)
	{
		viewer.m_PostSampler = CreateSampler
		(
			device,
			{
				.m_DebugName = "ViewerPostLinear",
				.m_AddressU = render::SamplerAddressMode::CLAMP_TO_EDGE,
				.m_AddressV = render::SamplerAddressMode::CLAMP_TO_EDGE,
				.m_AddressW = render::SamplerAddressMode::CLAMP_TO_EDGE,
				.m_UsesMips = false,
			}
		);

		render::GraphicsPipelineDesc postPipeline;
		postPipeline.m_VertexShader = viewer.m_PostVertexShader;
		postPipeline.m_ColorFormat = viewer.m_HdrFormat;
		// the post passes have no depth attachment
		postPipeline.m_DepthFormat = render::TextureFormat::NONE;
		postPipeline.m_IsDepthTestEnabled = false;
		postPipeline.m_IsDepthWriteEnabled = false;
		postPipeline.m_IsBackFaceCullingEnabled = false;
		postPipeline.m_DebugName = "viewer bloom bright";
		postPipeline.m_FragmentShader = viewer.m_BloomBrightFragment;
		viewer.m_BloomBrightPipeline = CreateGraphicsPipeline(device, postPipeline);
		postPipeline.m_DebugName = "viewer bloom down";
		postPipeline.m_FragmentShader = viewer.m_BloomDownFragment;
		viewer.m_BloomDownPipeline = CreateGraphicsPipeline(device, postPipeline);
		postPipeline.m_DebugName = "viewer bloom up";
		postPipeline.m_FragmentShader = viewer.m_BloomUpFragment;
		viewer.m_BloomUpPipeline = CreateGraphicsPipeline(device, postPipeline);
		postPipeline.m_DebugName = "viewer scene down";
		postPipeline.m_FragmentShader = viewer.m_SceneDownFragment;
		viewer.m_SceneDownPipeline = CreateGraphicsPipeline(device, postPipeline);
		postPipeline.m_DebugName = "viewer scene atlas";
		postPipeline.m_FragmentShader = viewer.m_SceneAtlasFragment;
		viewer.m_SceneAtlasPipeline = CreateGraphicsPipeline(device, postPipeline);
		postPipeline.m_DebugName = "viewer composite";
		postPipeline.m_FragmentShader = viewer.m_CompositeFragment;
		postPipeline.m_ColorFormat = render::TextureFormat::RGBA8;
		viewer.m_CompositePipeline = CreateGraphicsPipeline(device, postPipeline);
	}

	// The state of the opaque model draws; the other pipelines that draw the model start from it.
	static render::GraphicsPipelineDesc DescribeModelPipeline(const render::ModelViewer& viewer, const render::Device& device)
	{
		render::GraphicsPipelineDesc modelPipeline;
		modelPipeline.m_DebugName = "pbr model";
		// linear light; Post.hlsl makes the picture
		modelPipeline.m_ColorFormat = viewer.m_HdrFormat;
		modelPipeline.m_DepthFormat = render::ChooseSceneDepthFormat(device.m_Capabilities);
		modelPipeline.m_VertexShader = viewer.m_ModelVertexShader;
		modelPipeline.m_FragmentShader = viewer.m_ModelFragment;
		FillModelVertexLayout(modelPipeline);

		return modelPipeline;
	}

	void CreateViewerModelPipelines(render::ModelViewer& viewer, render::Device& device)
	{
		render::GraphicsPipelineDesc modelPipeline = DescribeModelPipeline(viewer, device);
		// The shadow pass draws the same vertices into a depth-only target; both faces cast, so thin geometry does not leak light.
		render::GraphicsPipelineDesc shadowPipeline = modelPipeline;
		shadowPipeline.m_DebugName = "pbr shadow";
		shadowPipeline.m_VertexShader = viewer.m_ShadowVertexShader;
		shadowPipeline.m_FragmentShader = viewer.m_ShadowFragmentShader;
		shadowPipeline.m_ColorFormat = render::TextureFormat::NONE;
		shadowPipeline.m_DepthFormat = render::TextureFormat::D16;
		shadowPipeline.m_IsBackFaceCullingEnabled = false;
		viewer.m_ShadowPipeline = CreateGraphicsPipeline(device, shadowPipeline);
		shadowPipeline.m_DebugName = "pbr shadow masked";
		shadowPipeline.m_VertexShader = viewer.m_ShadowMaskVertexShader;
		shadowPipeline.m_FragmentShader = viewer.m_ShadowMaskFragmentShader;
		viewer.m_ShadowMaskPipeline = CreateGraphicsPipeline(device, shadowPipeline);
		viewer.m_ShadowMap = CreateTexture
		(
			device,
			{
				.m_DebugName = "ViewerShadowMap",
				.m_Width = viewer.m_Shadow.m_Resolution,
				.m_Height = viewer.m_Shadow.m_Resolution,
				.m_Format = render::TextureFormat::D16,
				.m_IsSampledDepth = true,
			}
		);

		viewer.m_ShadowSampler = CreateSampler
		(
			device,
			{
				.m_DebugName = "ViewerShadowCompare",
				.m_MinFilter = render::SamplerFilterMode::NEAREST,
				.m_MagFilter = render::SamplerFilterMode::NEAREST,
				.m_MipFilter = render::SamplerFilterMode::NEAREST,
				.m_AddressU = render::SamplerAddressMode::CLAMP_TO_EDGE,
				.m_AddressV = render::SamplerAddressMode::CLAMP_TO_EDGE,
				.m_AddressW = render::SamplerAddressMode::CLAMP_TO_EDGE,
				.m_UsesMips = false,
				.m_IsComparison = true,
			}
		);

		viewer.m_ModelPipeline = CreateGraphicsPipeline(device, modelPipeline);
		modelPipeline.m_DebugName = "pbr model mirrored";
		modelPipeline.m_IsFrontFaceClockwise = true;
		viewer.m_ModelPipelineMirrored = CreateGraphicsPipeline(device, modelPipeline);
		modelPipeline.m_IsFrontFaceClockwise = false;
		modelPipeline.m_DebugName = "pbr model double sided";
		modelPipeline.m_IsBackFaceCullingEnabled = false;
		viewer.m_ModelPipelineDoubleSided = CreateGraphicsPipeline(device, modelPipeline);
		// Alpha-masked materials: the same state with the pixel shader that has the alpha test.
		modelPipeline.m_FragmentShader = viewer.m_MaskedFragment;
		modelPipeline.m_DebugName = "pbr model masked double sided";
		viewer.m_MaskedPipelineDoubleSided = CreateGraphicsPipeline(device, modelPipeline);
		modelPipeline.m_IsBackFaceCullingEnabled = true;
		modelPipeline.m_DebugName = "pbr model masked mirrored";
		modelPipeline.m_IsFrontFaceClockwise = true;
		viewer.m_MaskedPipelineMirrored = CreateGraphicsPipeline(device, modelPipeline);
		modelPipeline.m_IsFrontFaceClockwise = false;
		modelPipeline.m_DebugName = "pbr model masked";
		viewer.m_MaskedPipeline = CreateGraphicsPipeline(device, modelPipeline);
		modelPipeline.m_FragmentShader = viewer.m_ModelFragment;
		modelPipeline.m_IsBackFaceCullingEnabled = false;
		// Blended materials: the same shaders with source-alpha blending and no depth writes (they test against the opaque depth).
		modelPipeline.m_DebugName = "pbr model blend double sided";
		modelPipeline.m_IsBlendEnabled = true;
		modelPipeline.m_IsDepthWriteEnabled = false;
		viewer.m_BlendPipelineDoubleSided = CreateGraphicsPipeline(device, modelPipeline);
		modelPipeline.m_DebugName = "pbr model blend";
		modelPipeline.m_IsBackFaceCullingEnabled = true;
		viewer.m_BlendPipeline = CreateGraphicsPipeline(device, modelPipeline);
		modelPipeline.m_DebugName = "pbr model blend mirrored";
		modelPipeline.m_IsFrontFaceClockwise = true;
		viewer.m_BlendPipelineMirrored = CreateGraphicsPipeline(device, modelPipeline);
		// Transmissive materials: no blending (the shader adds the scene behind itself). They write depth: nearer objects come
		// later in the back-to-front order, but inside one object the triangles come in the order of the file.
		modelPipeline.m_IsBlendEnabled = false;
		modelPipeline.m_IsDepthWriteEnabled = true;
		modelPipeline.m_FragmentShader = viewer.m_TransmissionFragment;
		modelPipeline.m_IsFrontFaceClockwise = false;
		modelPipeline.m_IsBackFaceCullingEnabled = false;
		modelPipeline.m_DebugName = "pbr model transmission double sided";
		viewer.m_TransmissionPipelineDoubleSided = CreateGraphicsPipeline(device, modelPipeline);
		modelPipeline.m_IsBackFaceCullingEnabled = true;
		modelPipeline.m_DebugName = "pbr model transmission";
		viewer.m_TransmissionPipeline = CreateGraphicsPipeline(device, modelPipeline);
		modelPipeline.m_IsFrontFaceClockwise = true;
		modelPipeline.m_DebugName = "pbr model transmission mirrored";
		viewer.m_TransmissionPipelineMirrored = CreateGraphicsPipeline(device, modelPipeline);
	}

	void CreateViewerBackgroundAndDefaults(render::ModelViewer& viewer, render::Device& device)
	{
		render::GraphicsPipelineDesc background;
		background.m_DebugName = "pbr background";
		background.m_ColorFormat = viewer.m_HdrFormat;
		background.m_DepthFormat = render::ChooseSceneDepthFormat(device.m_Capabilities);
		background.m_VertexShader = viewer.m_BackgroundVertex;
		background.m_FragmentShader = viewer.m_BackgroundFragment;
		background.m_IsDepthTestEnabled = false;
		background.m_IsDepthWriteEnabled = false;
		background.m_IsBackFaceCullingEnabled = false;
		viewer.m_BackgroundPipeline = CreateGraphicsPipeline(device, background);
		viewer.m_DefaultWhite = CreateSolidTexture(viewer, "ViewerWhite");
		viewer.m_DefaultNormal = CreateSolidTexture(viewer, "ViewerFlatNormal");
	}

	// True when the model has glass and blended surfaces: only then the glass can show such a surface behind itself.
	static bool HasGlassAndBlendedMaterials(const render::ModelViewer& viewer)
	{
		bool hasGlass = false;
		bool hasBlended = false;

		for (const render::ViewerMaterial& material : viewer.m_Materials)
		{
			hasGlass = hasGlass || material.m_IsTransmissive;
			hasBlended = hasBlended || (!material.m_IsTransmissive && material.m_AlphaMode == AlphaMode::BLEND);
		}

		return hasGlass && hasBlended;
	}

	bool HasBehindGlassResources(const render::ModelViewer& viewer)
	{
		const bool hasBehindGlassPipeline = !core::IsNullHandle(viewer.m_BehindGlassPipeline);
		const bool hasGlassDepthPipeline = !core::IsNullHandle(viewer.m_GlassDepthPipeline);
		const bool hasGlassDepthSampler = !core::IsNullHandle(viewer.m_GlassDepthSampler);

		return hasBehindGlassPipeline && hasGlassDepthPipeline && hasGlassDepthSampler;
	}

	void DestroyBehindGlassResources(render::ModelViewer& viewer, render::Device& device)
	{
		DestroyGraphicsPipeline(device, viewer.m_BehindGlassPipeline);
		DestroyGraphicsPipeline(device, viewer.m_GlassDepthPipeline);
		DestroySampler(device, viewer.m_GlassDepthSampler);
		DestroyShader(device, viewer.m_BehindGlassFragment);
		DestroyShader(device, viewer.m_GlassDepthFragment);
		viewer.m_BehindGlassPipeline = {};
		viewer.m_GlassDepthPipeline = {};
		viewer.m_GlassDepthSampler = {};
		viewer.m_BehindGlassFragment = {};
		viewer.m_GlassDepthFragment = {};
	}

	// What the pass behind glass needs, made for the first model that has both kinds of material and kept from then on: the
	// depth of the glass alone, then the blended surfaces. Without it (a failed creation) glass shows no blended surface.
	void EnsureBehindGlassResources(render::ModelViewer& viewer, core::Allocator allocator)
	{
		const bool hasResources = HasBehindGlassResources(viewer);
		const bool isNeeded = HasGlassAndBlendedMaterials(viewer);

		if (hasResources || !isNeeded)
		{
			return;
		}

		render::Device& device = *viewer.m_Device;
		const char* const shaderDirectory = viewer.m_ShaderDirectory.c_str();
		viewer.m_BehindGlassFragment = LoadShader
		(
			device,
			allocator,
			shaderDirectory,
			"PSModelBehindGlass",
			render::ShaderStage::FRAGMENT,
			FRAGMENT_UNIFORM_COUNT_MODEL,
			render::PBR_TRANSMISSION_SAMPLER_COUNT
		);

		viewer.m_GlassDepthFragment = LoadShader
		(
			device,
			allocator,
			shaderDirectory,
			"PSGlassDepth",
			render::ShaderStage::FRAGMENT,
			FRAGMENT_UNIFORM_COUNT_MODEL,
			1
		);

		const render::GraphicsPipelineDesc modelPipeline = DescribeModelPipeline(viewer, device);
		render::GraphicsPipelineDesc glassDepth = modelPipeline;
		glassDepth.m_DebugName = "pbr glass depth";
		glassDepth.m_FragmentShader = viewer.m_GlassDepthFragment;
		glassDepth.m_ColorFormat = render::TextureFormat::NONE;
		glassDepth.m_IsBackFaceCullingEnabled = false;
		viewer.m_GlassDepthPipeline = CreateGraphicsPipeline(device, glassDepth);

		render::GraphicsPipelineDesc behindGlass = modelPipeline;
		behindGlass.m_DebugName = "pbr model behind glass";
		behindGlass.m_FragmentShader = viewer.m_BehindGlassFragment;
		behindGlass.m_IsBackFaceCullingEnabled = false;
		behindGlass.m_IsBlendEnabled = true;
		behindGlass.m_IsDepthWriteEnabled = false;
		viewer.m_BehindGlassPipeline = CreateGraphicsPipeline(device, behindGlass);

		viewer.m_GlassDepthSampler = CreateSampler
		(
			device,
			{
				.m_DebugName = "ViewerGlassDepth",
				.m_MinFilter = render::SamplerFilterMode::NEAREST,
				.m_MagFilter = render::SamplerFilterMode::NEAREST,
				.m_MipFilter = render::SamplerFilterMode::NEAREST,
				.m_AddressU = render::SamplerAddressMode::CLAMP_TO_EDGE,
				.m_AddressV = render::SamplerAddressMode::CLAMP_TO_EDGE,
				.m_AddressW = render::SamplerAddressMode::CLAMP_TO_EDGE,
				.m_UsesMips = false,
			}
		);

		if (!HasBehindGlassResources(viewer))
		{
			CORE_LOG_ERROR("render: the pass behind glass could not be made, glass shows no blended surface");
			DestroyBehindGlassResources(viewer, device);
		}
	}
} // namespace render
