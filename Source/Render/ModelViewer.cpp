// Source/Render/ModelViewer.cpp
// The PBR model viewer: uploads, camera, one frame graph pass; see ModelViewer.h.
#include "ModelViewer.h"

#include <algorithm>
#include <bit>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <utility>

#include "SDL3/SDL.h"

#include "Cull.h" // GetTimeInSeconds
#include "EnvironmentLighting.h"
#include "PackedVertex.h"
#include "SceneColorAtlas.h"
#include "ShaderBlobs.h"
#include "TextureCache.h"
#include "TextureUpload.h"

#include "Core/Assert.h"
#include "Core/Hash.h"
#include "Core/Log.h"
#include "Platform/FileRead.h"
#include "Profile/Profile.h"

namespace
{
	using render::BindGraphicsPipeline;
	using render::BufferHandle;
	using render::CreateTextureFromCompressed;
	using render::Device;
	using render::DrawIndexed;
	using render::EndFrame;
	using render::ExecuteFrameGraph;
	using render::FindLight;
	using render::FitDirectionalShadow;
	using render::FrameConstantsFragment;
	using render::FrameGraph;
	using render::FrameGraphAttachmentDesc;
	using render::FrameGraphExecuteResult;
	using render::FrameGraphPassBuilder;
	using render::FrameGraphPassContext;
	using render::FrameGraphTexture;
	using render::GetTimeInSeconds;
	using render::GraphicsPipelineDesc;
	using render::GraphicsPipelineHandle;
	using render::GraphMaterialPipelines;
	using render::ImageMipChain;
	using render::IndexType;
	using render::InvertMatrix;
	using render::LightHandle;
	using render::LightRecord;
	using render::MATERIAL_TEXTURE_SLOT_COUNT;
	using render::ModelImage;
	using render::ModelSampler;
	using render::ModelViewer;
	using render::PackedVertex;
	using render::PackLights;
	using render::PBR_CORE_TEXTURE_COUNT;
	using render::PBR_ENVIRONMENT_FIRST_REGISTER;
	using render::PBR_ENVIRONMENT_REGISTER_COUNT;
	using render::PBR_MODEL_SAMPLER_COUNT;
	using render::PBR_SCENE_COLOR_REGISTER;
	using render::PBR_SLOT_BASE_COLOR;
	using render::PBR_SLOT_SHEEN;
	using render::PBR_SLOT_SPECULAR;
	using render::PBR_TEXTURE_SLOT_COUNT;
	using render::PBR_TRANSMISSION_SAMPLER_COUNT;
	using render::PBRRegisterOfSlot;
	using render::PreparedModelImage;
	using render::PrepareModelImage;
	using render::PushFragmentUniforms;
	using render::PushVertexUniforms;
	using render::ReadShaderBlobForBackend;
	using render::RenderContext;
	using render::ResolveGraphTexture;
	using render::SAMPLER_SLOT_SHADOW;
	using render::SamplerAddressMode;
	using render::SamplerFilter;
	using render::SamplerFilterMode;
	using render::SamplerHandle;
	using render::SamplerWrap;
	using render::SCENE_COLOR_MAX_LEVELS;
	using render::SceneColorAtlasWidth;
	using render::SceneColorLevelCount;
	using render::SceneColorLevelExtent;
	using render::SelectLODByErrors;
	using render::ShaderHandle;
	using render::ShaderLights;
	using render::ShaderStage;
	using render::ShadowFit;
	using render::TextureCodecSupport;
	using render::TextureFormat;
	using render::TextureHandle;
	using render::TextureRole;
	using render::UPLOAD_RING_BYTES;
	using render::VertexFormat;
	using render::VIEWER_HDR_FORMAT;
	using render::VIEWER_MAX_BLOOM_LEVELS;
	using render::VIEWER_TEXTURE_SLOT_COUNT;
	using render::ViewerBloomLevelCount;
	using render::ViewerBloomSettings;
	using render::ViewerCamera;
	using render::ViewerDraw;
	using render::ViewerDrawBatch;
	using render::ViewerDrawLists;
	using render::ViewerFrameCost;
	using render::ViewerIndexRange;
	using render::ViewerLODRange;
	using render::ViewerMaterial;
	using render::ViewerPipelineVariant;
	using render::WriteDepthAttachment;

	constexpr f32 VIEWER_CLEAR_COLOR[4] = { 0.0f, 0.0f, 0.0f, 1.0f };
	// texels on the short side of the smallest bloom level
	constexpr u32 BLOOM_MIN_LEVEL_EDGE = 8;
	constexpr f32 BLOOM_MAX_INTENSITY = 4.0f;
	constexpr f32 BLOOM_MAX_THRESHOLD = 64.0f;
	constexpr f32 BLOOM_MIN_KNEE = 0.01f; // the soft threshold divides by the knee
	constexpr f32 BLOOM_MAX_KNEE = 16.0f;

	// Mirror of PostConstants in Shaders/Post.hlsl: three float4 rows.
	struct ViewerPostConstants
	{
		f32 m_ExposureBloom[4]; // exposure, bloom intensity, scatter, unused
		f32 m_Threshold[4]; // bright-pass threshold, knee, unused, unused
		// 1 / width and 1 / height of the first texture the pass reads, unused, unused
		f32 m_Texel[4];
	};
	static_assert(sizeof(ViewerPostConstants) == 48);

	// Edge of bloom level `level` (0 = half the picture) for a picture edge of `edge`.
	u32 BloomLevelExtent(u32 edge, u32 level)
	{
		return std::max(1u, edge >> (level + 1));
	}

	constexpr f32 FIT_MARGIN = 1.08f; // how much room the model gets around its bounding sphere
	constexpr u32 VERTEX_UNIFORM_SLOT_VIEW = 0;
	// view constants; the instance transforms are in the instance buffer
	constexpr u32 VERTEX_UNIFORM_COUNT_MODEL = 1;
	constexpr u32 VERTEX_STORAGE_SLOT_INSTANCES = 0; // g_Instances of Shaders/PBR.hlsl
	constexpr u32 VERTEX_STORAGE_COUNT_MODEL = 1;
	// the per-instance stream of rows of the instance buffer
	constexpr u32 VERTEX_SLOT_INSTANCE_INDEX = 1;
	// VertexInput.instanceIndex (TEXCOORD5) of Shaders/PBR.hlsl
	constexpr u32 VERTEX_LOCATION_INSTANCE_INDEX = 5;
	constexpr u32 INSTANCE_INDEX_STRIDE = sizeof(u32);
	// Instance indices of one frame at most: every draw once as a shadow caster and once in the opaque or blended pass.
	constexpr u32 INSTANCE_INDICES_PER_DRAW = 2;
	constexpr u32 FRAGMENT_UNIFORM_SLOT_FRAME = 0;
	constexpr u32 FRAGMENT_UNIFORM_SLOT_MATERIAL = 1;
	// the generated material's parameter block owns slot 0
	constexpr u32 GRAPH_UNIFORM_SLOT_FRAME = 1;
	// a pass that has put no material's constants and textures in place
	constexpr u32 NO_BOUND_MATERIAL = ~0u;
	constexpr u32 SAMPLER_SLOT_SPECULAR = 5;
	constexpr u32 SAMPLER_SLOT_BRDF = 6;

	// Layouts of the constant buffers in PBR.hlsl.
	struct ViewConstantsVertex
	{
		core::Mat4 m_ViewProjection;
		core::Mat4 m_InverseViewProjection;
	};
	static_assert(sizeof(ViewConstantsVertex) == 128);

	// One row of the instance buffer (StructuredBuffer<DrawConstantsVertex> g_Instances: six float4, a 96-byte stride).
	struct DrawConstantsVertex
	{
		f32 m_WorldRows[12];
		f32 m_NormalRows[12];
	};
	static_assert(sizeof(DrawConstantsVertex) == 96);
	// Rows packed into the upload ring per piece: a quarter of the ring, so a large model never asks for more than it holds.
	constexpr u32 INSTANCE_UPLOAD_CHUNK_ROWS = UPLOAD_RING_BYTES / 4 / sizeof(DrawConstantsVertex);

	// t8
	constexpr u32 SAMPLER_SLOT_FIRST_EXTENSION =
		PBR_ENVIRONMENT_FIRST_REGISTER + PBR_ENVIRONMENT_REGISTER_COUNT;
	static_assert(PBRRegisterOfSlot(PBR_SLOT_SPECULAR) == SAMPLER_SLOT_FIRST_EXTENSION);
	static_assert(PBRRegisterOfSlot(PBR_SLOT_SHEEN) + 1 == PBR_MODEL_SAMPLER_COUNT);
	constexpr u32 FRAGMENT_UNIFORM_COUNT_MODEL = 2; // frame constants, material constants
	// the transmission pass's own constants
	constexpr u32 FRAGMENT_UNIFORM_SLOT_TRANSMISSION = 2;
	constexpr u32 FRAGMENT_UNIFORM_COUNT_TRANSMISSION = 3;
	// Fragment samplers of the pass that blurs and packs the opaque scene: the scene, an unused second slot (Post.hlsl g_Second) and
	// the chain's levels 1 to SCENE_COLOR_MAX_LEVELS - 1.
	constexpr u32 SCENE_ATLAS_SAMPLER_COUNT = 2 + SCENE_COLOR_MAX_LEVELS - 1;
	constexpr u32 SCENE_ATLAS_FIRST_LEVEL_SLOT = 2;

	// Mirror of TransmissionConstants in Shaders/PBR.hlsl: what the transmission pass needs to find a refracted ray's pixel.
	struct TransmissionConstants
	{
		core::Mat4 m_ViewProjection;
		// width and height of the opaque scene, number of levels of its chain, unused
		f32 m_Picture[4];
	};
	static_assert(sizeof(TransmissionConstants) == 80);
	constexpr u32 VERTEX_LOCATION_SECOND_UV = 3;
	constexpr u32 VERTEX_LOCATION_TANGENT = 4;

	// Destroys every object of a graph-material set (null handles are skipped by the device).
	void DestroyGraphMaterialPipelines(Device& device, const GraphMaterialPipelines& pipelines)
	{
		DestroyGraphicsPipeline(device, pipelines.m_Pipeline);
		DestroyGraphicsPipeline(device, pipelines.m_PipelineBothSides);
		DestroyShader(device, pipelines.m_FragmentShader);
	}

	// The vertex layout of every pipeline that uses VSModel / VSShadow / VSShadowMask: one stream of PackedVertex and one
	// per-instance stream of instance buffer rows, the attributes at the locations of VertexInput in Shaders/PBR.hlsl.
	void FillModelVertexLayout(GraphicsPipelineDesc& desc)
	{
		desc.m_Slots[0] = { .m_Stride = sizeof(PackedVertex), .m_IsPerInstance = false };
		desc.m_Slots[VERTEX_SLOT_INSTANCE_INDEX] =
		{ .m_Stride = INSTANCE_INDEX_STRIDE,
													 .m_IsPerInstance = true };

		desc.m_SlotCount = 2;
		desc.m_Attributes[0] =
		{ .m_Location = 0,
								 .m_Slot = 0,
								 .m_Format = VertexFormat::FLOAT3,
								 .m_Offset = offsetof(PackedVertex, m_Position) };

		desc.m_Attributes[1] =
		{ .m_Location = 1,
								 .m_Slot = 0,
								 .m_Format = VertexFormat::SHORT2_NORM,
								 .m_Offset = offsetof(PackedVertex, m_Normal) };

		desc.m_Attributes[2] =
		{ .m_Location = 2,
								 .m_Slot = 0,
								 .m_Format = VertexFormat::HALF2,
								 .m_Offset = offsetof(PackedVertex, m_Uv0) };

		desc.m_Attributes[3] =
		{ .m_Location = VERTEX_LOCATION_SECOND_UV,
								 .m_Slot = 0,
								 .m_Format = VertexFormat::HALF2,
								 .m_Offset = offsetof(PackedVertex, m_Uv1) };

		desc.m_Attributes[4] =
		{ .m_Location = VERTEX_LOCATION_TANGENT,
								 .m_Slot = 0,
								 .m_Format = VertexFormat::SHORT2_NORM,
								 .m_Offset = offsetof(PackedVertex, m_Tangent) };

		desc.m_Attributes[5] =
		{ .m_Location = VERTEX_LOCATION_INSTANCE_INDEX,
								 .m_Slot = VERTEX_SLOT_INSTANCE_INDEX,
								 .m_Format = VertexFormat::UINT1,
								 .m_Offset = 0 };

		desc.m_AttributeCount = 6;
	}

	SamplerAddressMode ToDevice(SamplerWrap wrap)
	{
		switch (wrap)
		{
		case SamplerWrap::MIRRORED_REPEAT: return SamplerAddressMode::MIRRORED_REPEAT;
		case SamplerWrap::CLAMP_TO_EDGE: return SamplerAddressMode::CLAMP_TO_EDGE;
		default: return SamplerAddressMode::REPEAT;
		}
	}

	SamplerFilterMode ToDevice(SamplerFilter filter)
	{
		return filter == SamplerFilter::NEAREST ? SamplerFilterMode::NEAREST
												: SamplerFilterMode::LINEAR;
	}

	// A device sampler for a glTF sampler: wrap per axis, min / mag filter, mip filter, and no mip reads when the glTF
	// minification filter has no mipmap part. Invalid on failure (the binding then keeps the texture's own sampler).
	SamplerHandle CreateViewerSampler(Device& device, const ModelSampler& sampler)
	{
		return CreateSampler
		(
			device,
			{ .m_DebugName = "ModelSampler",
			  .m_MinFilter = ToDevice(sampler.m_MinFilter),
			  .m_MagFilter = ToDevice(sampler.m_MagFilter),
			  .m_MipFilter = ToDevice(sampler.m_MipFilter),
			  .m_AddressU = ToDevice(sampler.m_WrapU),
			  .m_AddressV = ToDevice(sampler.m_WrapV),
			  .m_AddressW = SamplerAddressMode::REPEAT,
			  .m_UsesMips = sampler.m_UsesMips }
		);
	}

	ShaderHandle LoadShader(
		Device& device,
		const char* directory,
		const char* entry,
		ShaderStage stage,
		u32 uniforms,
		u32 samplers,
		u32 storageBuffers = 0,
		const char* shaderFile = "PBR"
	)
	{
		std::vector<u8> spirv;
		std::vector<u8> dxil;

		if (!ReadShaderBlobForBackend
			(
				directory,
				shaderFile,
				entry,
				UsesSpirvShaders(device),
				spirv,
				dxil
			))
		{
			return {};
		}

		return CreateShader
		(
			device,
			{ .m_DebugName = entry,
			  .m_Stage = stage,
			  .m_EntryPoint = entry,
			  .m_Spirv = spirv.data(),
			  .m_SpirvSize = static_cast<u32>(spirv.size()),
			  .m_Dxil = dxil.data(),
			  .m_DxilSize = static_cast<u32>(dxil.size()),
			  .m_StorageBufferCount = storageBuffers,
			  .m_UniformBufferCount = uniforms,
			  .m_SamplerCount = samplers }
		);
	}

	// Rows of the inverse transpose of the linear part of `world`, up to a positive factor which the shader removes by
	// normalising: the cofactor matrix, negated for a mirroring transform (the cofactors carry the determinant's sign,
	// and normals would point into the surface). The fourth column is 0.
	void ComputeNormalRows(const core::Affine& world, f32 (&rows)[12])
	{
		const core::Vec3 r0 =
		{ .x = world.m_Values[0],
								.y = world.m_Values[1],
								.z = world.m_Values[2] };

		const core::Vec3 r1 =
		{ .x = world.m_Values[4],
								.y = world.m_Values[5],
								.z = world.m_Values[6] };

		const core::Vec3 r2 =
		{ .x = world.m_Values[8],
								.y = world.m_Values[9],
								.z = world.m_Values[10] };

		const core::Vec3 c0 = Cross(r1, r2);
		const core::Vec3 c1 = Cross(r2, r0);
		const core::Vec3 c2 = Cross(r0, r1);
		const core::Vec3 cofactors[3] = { c0, c1, c2 };
		const f32 sign = core::LinearDeterminant(world) < 0.0f ? -1.0f : 1.0f;

		for (u32 row = 0; row < 3; ++row)
		{
			rows[row * 4 + 0] = cofactors[row].x * sign;
			rows[row * 4 + 1] = cofactors[row].y * sign;
			rows[row * 4 + 2] = cofactors[row].z * sign;
			rows[row * 4 + 3] = 0.0f;
		}
	}

	// Packs the instance buffer row of every draw straight into the upload ring (no staging copy), in pieces the ring holds.
	// False when the ring refused a piece; the rows before it are queued.
	bool UploadInstanceRows(Device& device, BufferHandle buffer, std::span<const ViewerDraw> draws)
	{
		for (size_t first = 0; first < draws.size(); first += INSTANCE_UPLOAD_CHUNK_ROWS)
		{
			const u32 count =
				static_cast<u32>(std::min<size_t>(INSTANCE_UPLOAD_CHUNK_ROWS, draws.size() - first)
				);

			void* const memory = BeginUploadToBuffer
			(
				device,
				buffer,
				static_cast<u32>(first * sizeof(DrawConstantsVertex)),
				count * static_cast<u32>(sizeof(DrawConstantsVertex))
			);

			if (memory == nullptr)
			{
				return false;
			}

			DrawConstantsVertex* const rows = static_cast<DrawConstantsVertex*>(memory);

			for (u32 i = 0; i < count; ++i)
			{
				const ViewerDraw& draw = draws[first + i];
				std::memcpy
				(
					rows[i].m_WorldRows,
					draw.m_WorldFromLocal.m_Values,
					sizeof rows[i].m_WorldRows
				);

				std::memcpy(rows[i].m_NormalRows, draw.m_NormalRows, sizeof rows[i].m_NormalRows);
			}
		}

		return true;
	}

	// A 1 x 1 texture of one colour; its pixel is uploaded by ViewerSetModel (uploads need a frame, creation does not have one).
	TextureHandle CreateSolidTexture(ModelViewer& viewer, const char* name)
	{
		return CreateTexture
		(
			*viewer.m_Device,
			{ .m_DebugName = name,
			  .m_Width = 1,
			  .m_Height = 1,
			  .m_Format = TextureFormat::RGBA8,
			  .m_IsSampledOnly = true }
		);
	}

	// The codecs the viewer may compress model images to: none when compression is off.
	TextureCodecSupport ViewerCodecSupport(const ModelViewer& viewer)
	{
		return viewer.m_IsTextureCompressionEnabled
			? QueryTextureCodecSupport(viewer.m_Device->m_Capabilities)
			: TextureCodecSupport{};
	}

	// A model image with a full mip chain, compressed to the best format the device samples (BC7/BC5/BC4, ASTC 4x4;
	// TextureCompression.h) through the cache directory when the viewer has one; an image that stays RGBA8 is uploaded level
	// by level. Its prepared pixels (PrepareModelImage) are freed on return.
	TextureHandle CreateImageTexture(
		ModelViewer& viewer,
		const ModelImage& image,
		TextureRole role,
		jobs::JobSystem* jobs,
		const PreparedModelImage* ready = nullptr
	)
	{
		const bool isReady = ready != nullptr &&
			(!ready->m_Compressed.m_Levels.empty() || !ready->m_MipChain.m_Levels.empty());

		PreparedModelImage made;

		if (!isReady)
		{
			made = PrepareModelImage
			(
				viewer.m_TextureCacheDirectory,
				image,
				role,
				ViewerCodecSupport(viewer),
				{ .m_Quality = viewer.m_TextureQuality, .m_Jobs = jobs }
			);
		}

		const PreparedModelImage& prepared = isReady ? *ready : made;

		if (!prepared.m_Compressed.m_Levels.empty())
		{
			return CreateTextureFromCompressed
			(
				*viewer.m_Device,
				prepared.m_Compressed,
				"ModelImage"
			);
		}

		const ImageMipChain& chain = prepared.m_MipChain;
		const TextureHandle texture = CreateTexture
		(
			*viewer.m_Device,
			{ .m_DebugName = "ModelImage",
			  .m_Width = image.m_Width,
			  .m_Height = image.m_Height,
			  .m_Format = image.m_IsSrgb ? TextureFormat::RGBA8_SRGB : TextureFormat::RGBA8,
			  .m_MipLevels = static_cast<u32>(chain.m_Levels.size()),
			  .m_IsSampledOnly = true }
		);

		if (core::IsNullHandle(texture))
		{
			return texture;
		}

		for (u32 level = 0; level < chain.m_Levels.size(); ++level)
		{
			const u32 width = chain.m_Widths[level];
			const u32 height = chain.m_Heights[level];
			const u32 bytes = static_cast<u32>(chain.m_Levels[level].size());

			if (!UploadToTextureLevel
				(
					*viewer.m_Device,
					texture,
					chain.m_Levels[level].data(),
					bytes,
					width,
					height,
					level,
					0
				))
			{
				// A texture with a level missing would sample undefined memory: drop it, the material then reads its default.
				CORE_LOG_ERROR
				(
					"render: upload of level %u (%ux%u) of a model image failed",
					level,
					width,
					height
				);

				DestroyTexture(*viewer.m_Device, texture);

				return {};
			}
		}

		return texture;
	}

	// Everything that belongs to the loaded model, set aside while its replacement is built (ViewerSetModel).
	struct LoadedModel
	{
		std::vector<TextureHandle> m_ModelTextures;
		BufferHandle m_Vertices;
		BufferHandle m_Indices;
		BufferHandle m_InstanceBuffer;
		BufferHandle m_InstanceIndexBuffer;
		bool m_IsInstanceBufferDirty = false;
		IndexType m_IndexType = IndexType::UINT32;
		std::vector<SamplerHandle> m_Samplers;
		std::vector<ViewerDraw> m_Draws;
		std::vector<ViewerLODRange> m_LodRanges;
		std::vector<f32> m_LodErrors;
		std::vector<ViewerMaterial> m_Materials;
		std::vector<LightHandle> m_ModelLights;
	};

	LoadedModel MoveModel(ModelViewer& viewer)
	{
		return
		{
			.m_ModelTextures = std::move(viewer.m_ModelTextures),
			.m_Vertices = std::exchange(viewer.m_Vertices, {}),
			.m_Indices = std::exchange(viewer.m_Indices, {}),
			.m_InstanceBuffer = std::exchange(viewer.m_InstanceBuffer, {}),
			.m_InstanceIndexBuffer = std::exchange(viewer.m_InstanceIndexBuffer, {}),
			.m_IsInstanceBufferDirty = std::exchange(viewer.m_IsInstanceBufferDirty, false),
			.m_IndexType = viewer.m_IndexType,
			.m_Samplers = std::move(viewer.m_Samplers),
			.m_Draws = std::move(viewer.m_Draws),
			.m_LodRanges = std::move(viewer.m_LodRanges),
			.m_LodErrors = std::move(viewer.m_LodErrors),
			.m_Materials = std::move(viewer.m_Materials),
			.m_ModelLights = std::move(viewer.m_ModelLights),
		};
	}

	void RestoreModel(ModelViewer& viewer, LoadedModel&& model)
	{
		viewer.m_ModelTextures = std::move(model.m_ModelTextures);
		viewer.m_Vertices = std::exchange(model.m_Vertices, {});
		viewer.m_Indices = std::exchange(model.m_Indices, {});
		viewer.m_InstanceBuffer = std::exchange(model.m_InstanceBuffer, {});
		viewer.m_InstanceIndexBuffer = std::exchange(model.m_InstanceIndexBuffer, {});
		viewer.m_IsInstanceBufferDirty = model.m_IsInstanceBufferDirty;
		viewer.m_IndexType = model.m_IndexType;
		viewer.m_Samplers = std::move(model.m_Samplers);
		viewer.m_Draws = std::move(model.m_Draws);
		viewer.m_LodRanges = std::move(model.m_LodRanges);
		viewer.m_LodErrors = std::move(model.m_LodErrors);
		viewer.m_Materials = std::move(model.m_Materials);
		viewer.m_ModelLights = std::move(model.m_ModelLights);
	}

	void DestroyModel(ModelViewer& viewer, LoadedModel& model)
	{
		Device& device = *viewer.m_Device;

		for (const TextureHandle texture : model.m_ModelTextures)
		{
			DestroyTexture(device, texture);
		}

		DestroyBuffer(device, model.m_Vertices);
		DestroyBuffer(device, model.m_Indices);
		DestroyBuffer(device, model.m_InstanceBuffer);
		DestroyBuffer(device, model.m_InstanceIndexBuffer);

		for (const SamplerHandle sampler : model.m_Samplers)
		{
			DestroySampler(device, sampler);
		}
	}

	void ReleaseModel(ModelViewer& viewer)
	{
		Device& device = *viewer.m_Device;

		for (const TextureHandle texture : viewer.m_ModelTextures)
		{
			DestroyTexture(device, texture);
		}

		viewer.m_ModelTextures.clear();
		DestroyBuffer(device, viewer.m_Vertices);
		DestroyBuffer(device, viewer.m_Indices);
		DestroyBuffer(device, viewer.m_InstanceBuffer);
		DestroyBuffer(device, viewer.m_InstanceIndexBuffer);
		viewer.m_Vertices = {};
		viewer.m_Indices = {};
		viewer.m_InstanceBuffer = {};
		viewer.m_InstanceIndexBuffer = {};
		viewer.m_IsInstanceBufferDirty = false;

		for (const SamplerHandle sampler : viewer.m_Samplers)
		{
			DestroySampler(device, sampler);
		}

		viewer.m_Samplers.clear();
		viewer.m_Draws.clear();
		viewer.m_LodRanges.clear();
		viewer.m_LodErrors.clear();
		viewer.m_Materials.clear();

		for (const LightHandle light : viewer.m_ModelLights)
		{
			RemoveLight(viewer.m_Lights, light);
		}

		viewer.m_ModelLights.clear();
	}

	// Without its environment the viewer draws nothing (ViewerRender), rather than light the model from textures that
	// hold no data.
	void ReleaseEnvironment(ModelViewer& viewer)
	{
		DestroyTexture(*viewer.m_Device, viewer.m_SpecularCube);
		DestroyTexture(*viewer.m_Device, viewer.m_BackgroundCube);
		DestroyTexture(*viewer.m_Device, viewer.m_BrdfLut);
		viewer.m_SpecularCube = {};
		viewer.m_BackgroundCube = {};
		viewer.m_BrdfLut = {};
	}

	TextureHandle CreateViewerColorTarget(Device& device, u32 width, u32 height)
	{
		return CreateTexture
		(
			device,
			{
				.m_DebugName = "ViewerColor",
				.m_Width = width,
				.m_Height = height,
				.m_Format = TextureFormat::RGBA8,
			}
		);
	}
} // namespace

namespace
{
	// Appended to the generated material HLSL. Uses MaterialInputs / MaterialSurface / EvaluateMaterial from it and ShadePbr from
	// PBRLighting.hlsli; the varyings match VSModel of PBR.hlsl, which is the vertex shader of the graph pipeline too.
	const char* const GRAPH_MATERIAL_WRAPPER_HLSL = R"(
// ---------------------------------------------------------------- model viewer wrapper (Source/Render/ModelViewer.cpp)
struct GraphVaryings
{
    float4 clip : SV_Position;
    float3 worldPosition : TEXCOORD0;
    float3 worldNormal : TEXCOORD1;
    float2 uv : TEXCOORD2;
};

float4 PSGraph(GraphVaryings v) : SV_Target0
{
    MaterialInputs mi;
    mi.uv = v.uv;
    mi.normal = normalize(v.worldNormal);
    mi.position = v.worldPosition;
    mi.view = normalize(g_Frame.cameraPosition.xyz - v.worldPosition);
    if (dot(mi.normal, mi.view) < 0.0)
    {
        mi.normal = -mi.normal;
    }
    const MaterialSurface s = EvaluateMaterial(mi);
    const float ior = max(s.specular_ior, 1.0);
    const float f0Dielectric = ((ior - 1.0) / (ior + 1.0)) * ((ior - 1.0) / (ior + 1.0));
    const float3 n = dot(s.geometry_normal, s.geometry_normal) > 0.0 ? normalize(s.geometry_normal) : mi.normal;
    const float3 color = ShadePbr(s.base_color, saturate(s.base_metalness), clamp(s.specular_roughness, 0.04, 1.0), f0Dielectric, v.worldPosition, n, mi.view, 1.0, s.emission_color);
    return float4(color, 1.0);
}
)";

	f32 GetMilliseconds(f64 fromSeconds, f64 toSeconds)
	{
		return static_cast<f32>((toSeconds - fromSeconds) * 1000.0);
	}

	// Every uniform push of ViewerRender goes through these three, so ViewerFrameCost counts all of them.
	void PushVertexConstants(
		Device& device,
		ViewerFrameCost& cost,
		u32 slot,
		const void* data,
		u32 size
	)
	{
		PushVertexUniforms(device, slot, data, size);
		++cost.m_UniformPushes;
		cost.m_VertexUniformBytes += size;
	}

	void PushFragmentConstants(
		Device& device,
		ViewerFrameCost& cost,
		u32 slot,
		const void* data,
		u32 size
	)
	{
		PushFragmentUniforms(device, slot, data, size);
		++cost.m_UniformPushes;
		cost.m_FragmentUniformBytes += size;
	}

	// Level of detail: the coarsest simplified level whose error stays under viewer.m_LodMaxErrorPixels at the draw's distance,
	// or the full mesh.
	ViewerIndexRange ChooseDrawRange(
		const ModelViewer& viewer,
		const ViewerDraw& draw,
		core::Vec3 eye,
		f32 lodPixelsPerWorldUnit
	)
	{
		if (viewer.m_UsesLods && draw.m_LodCount > 0)
		{
			const u32 level = SelectLODByErrors
			(
				viewer.m_LodErrors.data() + draw.m_FirstLod,
				draw.m_LodCount,
				draw.m_WorldScale,
				Length(draw.m_WorldCenter - eye),
				lodPixelsPerWorldUnit,
				viewer.m_LodMaxErrorPixels
			);

			if (level > 0)
			{
				const ViewerLODRange& range = viewer.m_LodRanges[draw.m_FirstLod + level - 1];

				return { .m_FirstIndex = range.m_FirstIndex,
					.m_IndexCount = range.m_IndexCount };
			}
		}

		return { .m_FirstIndex = draw.m_FirstIndex, .m_IndexCount = draw.m_IndexCount };
	}

	// The model's two vertex streams: the vertices, and the instance buffer row of every instance of the frame's batches.
	void BindModelVertexStreams(Device& device, const ModelViewer& viewer)
	{
		const BufferHandle streams[] = { viewer.m_Vertices, viewer.m_InstanceIndexBuffer };
		BindVertexBuffers(device, 0, streams, 2);
	}
} // namespace

namespace render
{
	static void LoadViewerModelShaders(
		ModelViewer& viewer,
		Device& device,
		const char* shaderDirectory,
		core::Allocator allocator
	)
	{
		viewer.m_ModelVertexShader = LoadShader
		(
			device,
			shaderDirectory,
			"VSModel",
			ShaderStage::VERTEX,
			VERTEX_UNIFORM_COUNT_MODEL,
			0,
			VERTEX_STORAGE_COUNT_MODEL
		);

		viewer.m_ModelFragment = LoadShader
		(
			device,
			shaderDirectory,
			"PSModel",
			ShaderStage::FRAGMENT,
			FRAGMENT_UNIFORM_COUNT_MODEL,
			PBR_MODEL_SAMPLER_COUNT
		);

		viewer.m_TransmissionFragment = LoadShader
		(
			device,
			shaderDirectory,
			"PSModelTransmission",
			ShaderStage::FRAGMENT,
			FRAGMENT_UNIFORM_COUNT_TRANSMISSION,
			PBR_TRANSMISSION_SAMPLER_COUNT
		);

		viewer.m_Lights = CreateLightTable(MAX_LIGHTS, allocator);
		viewer.m_ShadowVertexShader = LoadShader
		(
			device,
			shaderDirectory,
			"VSShadow",
			ShaderStage::VERTEX,
			VERTEX_UNIFORM_COUNT_MODEL,
			0,
			VERTEX_STORAGE_COUNT_MODEL
		);

		viewer.m_ShadowFragmentShader =
			LoadShader(device, shaderDirectory, "PSShadow", ShaderStage::FRAGMENT, 0, 0);

		viewer.m_ShadowMaskVertexShader = LoadShader
		(
			device,
			shaderDirectory,
			"VSShadowMask",
			ShaderStage::VERTEX,
			VERTEX_UNIFORM_COUNT_MODEL,
			0,
			VERTEX_STORAGE_COUNT_MODEL
		);

		viewer.m_ShadowMaskFragmentShader = LoadShader
		(
			device,
			shaderDirectory,
			"PSShadowMask",
			ShaderStage::FRAGMENT,
			FRAGMENT_UNIFORM_COUNT_MODEL,
			1
		);

		viewer.m_BackgroundVertex =
			LoadShader(device, shaderDirectory, "VSBackground", ShaderStage::VERTEX, 1, 0);

		viewer.m_BackgroundFragment = LoadShader
		(
			device,
			shaderDirectory,
			"PSBackground",
			ShaderStage::FRAGMENT,
			1,
			VIEWER_TEXTURE_SLOT_COUNT
		);
	}

	static void LoadViewerPostShaders(
		ModelViewer& viewer,
		Device& device,
		const char* shaderDirectory,
		u32 width,
		u32 height
	)
	{
		viewer.m_ColorTarget = CreateViewerColorTarget(device, width, height);
		viewer.m_PostVertexShader =
			LoadShader(device, shaderDirectory, "VSPost", ShaderStage::VERTEX, 0, 0, 0, "Post");

		viewer.m_BloomBrightFragment = LoadShader
		(
			device,
			shaderDirectory,
			"PSBloomBright",
			ShaderStage::FRAGMENT,
			1,
			1,
			0,
			"Post"
		);

		viewer.m_BloomDownFragment = LoadShader
		(
			device,
			shaderDirectory,
			"PSBloomDown",
			ShaderStage::FRAGMENT,
			1,
			1,
			0,
			"Post"
		);

		viewer.m_BloomUpFragment = LoadShader
		(
			device,
			shaderDirectory,
			"PSBloomUp",
			ShaderStage::FRAGMENT,
			1,
			2,
			0,
			"Post"
		);

		viewer.m_CompositeFragment = LoadShader
		(
			device,
			shaderDirectory,
			"PSComposite",
			ShaderStage::FRAGMENT,
			1,
			2,
			0,
			"Post"
		);

		viewer.m_SceneDownFragment = LoadShader
		(
			device,
			shaderDirectory,
			"PSSceneDown",
			ShaderStage::FRAGMENT,
			1,
			1,
			0,
			"Post"
		);

		viewer.m_SceneAtlasFragment = LoadShader
		(
			device,
			shaderDirectory,
			"PSSceneAtlas",
			ShaderStage::FRAGMENT,
			1,
			SCENE_ATLAS_SAMPLER_COUNT,
			0,
			"Post"
		);
	}

	static void CreateViewerPostPipelines(ModelViewer& viewer, Device& device)
	{
		viewer.m_PostSampler = CreateSampler
		(
			device,
			{ .m_DebugName = "ViewerPostLinear",
			  .m_AddressU = SamplerAddressMode::CLAMP_TO_EDGE,
			  .m_AddressV = SamplerAddressMode::CLAMP_TO_EDGE,
			  .m_AddressW = SamplerAddressMode::CLAMP_TO_EDGE,
			  .m_UsesMips = false }
		);

		GraphicsPipelineDesc postPipeline;
		postPipeline.m_VertexShader = viewer.m_PostVertexShader;
		postPipeline.m_ColorFormat = VIEWER_HDR_FORMAT;
		// the post passes have no depth attachment
		postPipeline.m_DepthFormat = TextureFormat::NONE;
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
		postPipeline.m_ColorFormat = TextureFormat::RGBA8;
		viewer.m_CompositePipeline = CreateGraphicsPipeline(device, postPipeline);
	}

	static void CreateViewerModelPipelines(ModelViewer& viewer, Device& device)
	{
		GraphicsPipelineDesc modelPipeline;
		modelPipeline.m_DebugName = "pbr model";
		// linear light; Post.hlsl makes the picture
		modelPipeline.m_ColorFormat = VIEWER_HDR_FORMAT;
		modelPipeline.m_VertexShader = viewer.m_ModelVertexShader;
		modelPipeline.m_FragmentShader = viewer.m_ModelFragment;
		FillModelVertexLayout(modelPipeline);
		// The shadow pass draws the same vertices into a depth-only target; both faces cast, so thin geometry does not leak light.
		GraphicsPipelineDesc shadowPipeline = modelPipeline;
		shadowPipeline.m_DebugName = "pbr shadow";
		shadowPipeline.m_VertexShader = viewer.m_ShadowVertexShader;
		shadowPipeline.m_FragmentShader = viewer.m_ShadowFragmentShader;
		shadowPipeline.m_ColorFormat = TextureFormat::NONE;
		shadowPipeline.m_DepthFormat = TextureFormat::D16;
		shadowPipeline.m_IsBackFaceCullingEnabled = false;
		viewer.m_ShadowPipeline = CreateGraphicsPipeline(device, shadowPipeline);
		shadowPipeline.m_DebugName = "pbr shadow masked";
		shadowPipeline.m_VertexShader = viewer.m_ShadowMaskVertexShader;
		shadowPipeline.m_FragmentShader = viewer.m_ShadowMaskFragmentShader;
		viewer.m_ShadowMaskPipeline = CreateGraphicsPipeline(device, shadowPipeline);
		viewer.m_ShadowMap = CreateTexture
		(
			device,
			{ .m_DebugName = "ViewerShadowMap",
			  .m_Width = viewer.m_Shadow.m_Resolution,
			  .m_Height = viewer.m_Shadow.m_Resolution,
			  .m_Format = TextureFormat::D16,
			  .m_IsSampledDepth = true }
		);

		viewer.m_ShadowSampler = CreateSampler
		(
			device,
			{ .m_DebugName = "ViewerShadowCompare",
			  .m_MinFilter = SamplerFilterMode::NEAREST,
			  .m_MagFilter = SamplerFilterMode::NEAREST,
			  .m_MipFilter = SamplerFilterMode::NEAREST,
			  .m_AddressU = SamplerAddressMode::CLAMP_TO_EDGE,
			  .m_AddressV = SamplerAddressMode::CLAMP_TO_EDGE,
			  .m_AddressW = SamplerAddressMode::CLAMP_TO_EDGE,
			  .m_UsesMips = false,
			  .m_IsComparison = true }
		);

		viewer.m_ModelPipeline = CreateGraphicsPipeline(device, modelPipeline);
		modelPipeline.m_DebugName = "pbr model mirrored";
		modelPipeline.m_IsFrontFaceClockwise = true;
		viewer.m_ModelPipelineMirrored = CreateGraphicsPipeline(device, modelPipeline);
		modelPipeline.m_IsFrontFaceClockwise = false;
		modelPipeline.m_DebugName = "pbr model double sided";
		modelPipeline.m_IsBackFaceCullingEnabled = false;
		viewer.m_ModelPipelineDoubleSided = CreateGraphicsPipeline(device, modelPipeline);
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
		// Transmissive materials: no blending (the shader adds the scene behind itself), tested against the opaque depth, no depth
		// writes: nearer surfaces come later in the back-to-front order and replace the farther ones.
		modelPipeline.m_IsBlendEnabled = false;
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

	static void CreateViewerBackgroundAndDefaults(ModelViewer& viewer, Device& device)
	{
		GraphicsPipelineDesc background;
		background.m_DebugName = "pbr background";
		background.m_ColorFormat = VIEWER_HDR_FORMAT;
		background.m_VertexShader = viewer.m_BackgroundVertex;
		background.m_FragmentShader = viewer.m_BackgroundFragment;
		background.m_IsDepthTestEnabled = false;
		background.m_IsDepthWriteEnabled = false;
		background.m_IsBackFaceCullingEnabled = false;
		viewer.m_BackgroundPipeline = CreateGraphicsPipeline(device, background);
		viewer.m_DefaultWhite = CreateSolidTexture(viewer, "ViewerWhite");
		viewer.m_DefaultNormal = CreateSolidTexture(viewer, "ViewerFlatNormal");
	}

	static bool HasAllViewerResources(const ModelViewer& viewer)
	{
		return !core::IsNullHandle(viewer.m_ModelVertexShader) &&
			!core::IsNullHandle(viewer.m_ModelFragment) &&
			!core::IsNullHandle(viewer.m_BackgroundVertex) &&
			!core::IsNullHandle(viewer.m_BackgroundFragment) &&
			!core::IsNullHandle(viewer.m_ModelPipeline) &&
			!core::IsNullHandle(viewer.m_ModelPipelineDoubleSided) &&
			!core::IsNullHandle(viewer.m_BackgroundPipeline) &&
			!core::IsNullHandle(viewer.m_ColorTarget) &&
			!core::IsNullHandle(viewer.m_ShadowPipeline) &&
			!core::IsNullHandle(viewer.m_ShadowMap) &&
			!core::IsNullHandle(viewer.m_ShadowSampler) &&
			!core::IsNullHandle(viewer.m_ShadowMaskPipeline) &&
			!core::IsNullHandle(viewer.m_BlendPipeline) &&
			!core::IsNullHandle(viewer.m_BlendPipelineDoubleSided) &&
			!core::IsNullHandle(viewer.m_ModelPipelineMirrored) &&
			!core::IsNullHandle(viewer.m_BlendPipelineMirrored) &&
			!core::IsNullHandle(viewer.m_DefaultWhite) &&
			!core::IsNullHandle(viewer.m_DefaultNormal) &&
			!core::IsNullHandle(viewer.m_BloomBrightPipeline) &&
			!core::IsNullHandle(viewer.m_BloomDownPipeline) &&
			!core::IsNullHandle(viewer.m_BloomUpPipeline) &&
			!core::IsNullHandle(viewer.m_CompositePipeline) &&
			!core::IsNullHandle(viewer.m_PostSampler) &&
			!core::IsNullHandle(viewer.m_TransmissionPipeline) &&
			!core::IsNullHandle(viewer.m_TransmissionPipelineDoubleSided) &&
			!core::IsNullHandle(viewer.m_TransmissionPipelineMirrored) &&
			!core::IsNullHandle(viewer.m_SceneDownPipeline) &&
			!core::IsNullHandle(viewer.m_SceneAtlasPipeline);
	}

	bool CreateModelViewer(
		ModelViewer& viewer,
		Device& device,
		u32 width,
		u32 height,
		const char* shaderDirectory,
		core::Allocator allocator
	)
	{
		viewer = ModelViewer{};
		viewer.m_Device = &device;
		viewer.m_Width = width;
		viewer.m_ShaderDirectory = shaderDirectory;
		viewer.m_Height = height;
		LoadViewerModelShaders(viewer, device, shaderDirectory, allocator);
		LoadViewerPostShaders(viewer, device, shaderDirectory, width, height);
		CreateViewerPostPipelines(viewer, device);
		CreateViewerModelPipelines(viewer, device);
		CreateViewerBackgroundAndDefaults(viewer, device);
		// The pixels of the default textures are uploaded by ViewerSetModel.
		const bool ok = HasAllViewerResources(viewer);

		if (!ok)
		{
			DestroyModelViewer(viewer);
		}

		return ok;
	}

	bool ResizeModelViewer(ModelViewer& viewer, u32 width, u32 height)
	{
		if (width == viewer.m_Width && height == viewer.m_Height)
		{
			return true;
		}

		if (viewer.m_Device == nullptr || width == 0 || height == 0)
		{
			return false;
		}

		// The colour target is the only kept resource of the picture's size: depth is a transient of the frame graph.
		const TextureHandle resized = CreateViewerColorTarget(*viewer.m_Device, width, height);

		if (core::IsNullHandle(resized))
		{
			return false;
		}

		DestroyTexture(*viewer.m_Device, viewer.m_ColorTarget);
		viewer.m_ColorTarget = resized;
		viewer.m_Width = width;
		viewer.m_Height = height;
		++viewer.m_ContentRevision;

		return true;
	}

	void DestroyModelViewer(ModelViewer& viewer)
	{
		if (viewer.m_Device != nullptr)
		{
			Device& device = *viewer.m_Device;
			ReleaseModel(viewer);
			DestroyTexture(device, viewer.m_SpecularCube);
			DestroyTexture(device, viewer.m_BackgroundCube);
			DestroyTexture(device, viewer.m_BrdfLut);
			DestroyTexture(device, viewer.m_DefaultWhite);
			DestroyTexture(device, viewer.m_DefaultNormal);
			DestroyTexture(device, viewer.m_ColorTarget);
			DestroyTexture(device, viewer.m_ShadowMap);
			DestroySampler(device, viewer.m_ShadowSampler);
			DestroyGraphicsPipeline(device, viewer.m_ShadowPipeline);
			DestroyShader(device, viewer.m_ShadowVertexShader);
			DestroyShader(device, viewer.m_ShadowFragmentShader);
			DestroyGraphicsPipeline(device, viewer.m_ShadowMaskPipeline);
			DestroyShader(device, viewer.m_ShadowMaskVertexShader);
			DestroyShader(device, viewer.m_ShadowMaskFragmentShader);
			DestroyGraphicsPipeline(device, viewer.m_BlendPipeline);
			DestroyGraphicsPipeline(device, viewer.m_BlendPipelineDoubleSided);
			DestroyGraphicsPipeline(device, viewer.m_BlendPipelineMirrored);
			DestroyLightTable(viewer.m_Lights);
			DestroyGraphicsPipeline(device, viewer.m_ModelPipeline);
			DestroyGraphicsPipeline(device, viewer.m_ModelPipelineDoubleSided);
			DestroyGraphicsPipeline(device, viewer.m_ModelPipelineMirrored);
			// before the set's fragment shader
			DestroyGraphicsPipeline(device, viewer.m_GraphPipelineMirrored);

			DestroyGraphMaterialPipelines(device, viewer.m_GraphPipelines);

			for (const TextureHandle texture : viewer.m_GraphTextures)
			{
				DestroyTexture(device, texture);
			}

			DestroyGraphicsPipeline(device, viewer.m_BackgroundPipeline);
			DestroyShader(device, viewer.m_ModelVertexShader);
			DestroyShader(device, viewer.m_ModelFragment);
			DestroyShader(device, viewer.m_BackgroundVertex);
			DestroyShader(device, viewer.m_BackgroundFragment);
			DestroyGraphicsPipeline(device, viewer.m_BloomBrightPipeline);
			DestroyGraphicsPipeline(device, viewer.m_BloomDownPipeline);
			DestroyGraphicsPipeline(device, viewer.m_BloomUpPipeline);
			DestroyGraphicsPipeline(device, viewer.m_CompositePipeline);
			DestroyGraphicsPipeline(device, viewer.m_TransmissionPipeline);
			DestroyGraphicsPipeline(device, viewer.m_TransmissionPipelineDoubleSided);
			DestroyGraphicsPipeline(device, viewer.m_TransmissionPipelineMirrored);
			DestroyGraphicsPipeline(device, viewer.m_SceneDownPipeline);
			DestroyGraphicsPipeline(device, viewer.m_SceneAtlasPipeline);
			DestroyShader(device, viewer.m_TransmissionFragment);
			DestroyShader(device, viewer.m_SceneDownFragment);
			DestroyShader(device, viewer.m_SceneAtlasFragment);
			DestroySampler(device, viewer.m_PostSampler);
			DestroyShader(device, viewer.m_PostVertexShader);
			DestroyShader(device, viewer.m_BloomBrightFragment);
			DestroyShader(device, viewer.m_BloomDownFragment);
			DestroyShader(device, viewer.m_BloomUpFragment);
			DestroyShader(device, viewer.m_CompositeFragment);
			DestroyGPUPool(viewer.m_FrameGraphGpuPool, device);
		}

		viewer = ModelViewer{};
	}

	void ViewerSetInstanceTransforms(
		ModelViewer& viewer,
		std::span<const core::Affine> worlds,
		std::span<const u8> shown
	)
	{
		const size_t count = std::min(viewer.m_Draws.size(), worlds.size());
		++viewer.m_ContentRevision;
		viewer.m_IsInstanceBufferDirty = true; // the next ViewerRender uploads the rows again

		for (size_t i = 0; i < count; ++i)
		{
			ViewerDraw& draw = viewer.m_Draws[i];
			draw.m_WorldFromLocal = worlds[i];
			draw.m_WorldScale = core::MaxAxisScale(worlds[i]);
			ComputeNormalRows(worlds[i], draw.m_NormalRows);
			draw.m_WorldCenter = core::TransformPoint(worlds[i], draw.m_LocalCenter);
			draw.m_IsVisible = i >= shown.size() || shown[i] != 0;
		}

		viewer.m_GrownBoundingSphere =
			GrowViewerBoundingSphere(viewer.m_BoundingSphere, viewer.m_Draws);
	}

	// Appends every primitive's indices (and its simplified levels) to one index buffer; returns the largest vertex count of
	// any primitive.
	static size_t BuildModelIndices(
		ModelViewer& viewer,
		const ModelAsset& model,
		const core::Array<u32>& baseVertices,
		std::vector<u32>& indices,
		std::vector<ViewerDraw>& primitiveSlices
	)
	{
		size_t largestVertexCount = 0;

		for (size_t p = 0; p < model.m_Primitives.size(); ++p)
		{
			const MeshGeometry& mesh = model.m_Primitives[p].m_Mesh;
			largestVertexCount = std::max(largestVertexCount, mesh.m_Vertices.size());
			primitiveSlices[p].m_BaseVertex = static_cast<i32>(baseVertices[p]);
			primitiveSlices[p].m_FirstIndex = static_cast<u32>(indices.size());
			primitiveSlices[p].m_IndexCount = static_cast<u32>(mesh.m_Indices.size());
			indices.insert(indices.end(), mesh.m_Indices.begin(), mesh.m_Indices.end());
			// Simplified levels (MeshOptimize.h) follow the full mesh in the shared index buffer and use the same vertices.
			const ModelPrimitive& source = model.m_Primitives[p];
			primitiveSlices[p].m_FirstLod = static_cast<u32>(viewer.m_LodRanges.size());
			primitiveSlices[p].m_LodCount = static_cast<u32>(source.m_Lods.size());
			const u32 lodBase = static_cast<u32>(indices.size());
			indices.insert(indices.end(), source.m_LodIndices.begin(), source.m_LodIndices.end());

			for (const MeshLOD& lod : source.m_Lods)
			{
				viewer.m_LodRanges.push_back({ .m_FirstIndex = lodBase + lod.m_FirstIndex,
											   .m_IndexCount = lod.m_IndexCount,
											   .m_Error = lod.m_Error });

				viewer.m_LodErrors.push_back(lod.m_Error);
			}
		}

		return largestVertexCount;
	}

	// Creates the model's four buffers; false when one is past the buffer size limit or fails to create.
	static bool CreateModelBuffers(
		ModelViewer& viewer,
		const ModelAsset& model,
		u64 vertexBytes,
		size_t indexCount
	)
	{
		Device& device = *viewer.m_Device;
		// A buffer size is a u32: a model past 4 GiB of vertices or indices is refused, not truncated.
		const u64 instanceBytes =
			static_cast<u64>(model.m_Instances.size()) * sizeof(DrawConstantsVertex);

		const u64 instanceIndexBytes = static_cast<u64>(model.m_Instances.size()) *
			INSTANCE_INDICES_PER_DRAW * INSTANCE_INDEX_STRIDE;
		const u64 indexBytesTotal = static_cast<u64>(indexCount) * IndexBytes(viewer.m_IndexType);

		const u64 largestBufferBytes =
			std::max({ vertexBytes, indexBytesTotal, instanceBytes, instanceIndexBytes });

		if (largestBufferBytes > UINT32_MAX)
		{
			CORE_LOG_ERROR
			(
				"render: the model needs a %llu-byte buffer, more than a buffer can hold",
				static_cast<unsigned long long>(largestBufferBytes)
			);

			return false;
		}

		viewer.m_Vertices = CreateBuffer
		(
			device,
			{ .m_DebugName = "ViewerVertices",
			  .m_Size = static_cast<u32>(vertexBytes),
			  .m_Usage = BUFFER_USAGE_VERTEX }
		);

		viewer.m_Indices = CreateBuffer
		(
			device,
			{ .m_DebugName = "ViewerIndices",
			  .m_Size = static_cast<u32>(indexCount * IndexBytes(viewer.m_IndexType)),
			  .m_Usage = BUFFER_USAGE_INDEX }
		);

		viewer.m_InstanceBuffer = CreateBuffer
		(
			device,
			{ .m_DebugName = "ViewerInstances",
			  .m_Size = static_cast<u32>(instanceBytes),
			  .m_Usage = BUFFER_USAGE_STORAGE_READ }
		);

		viewer.m_InstanceIndexBuffer = CreateBuffer
		(
			device,
			{ .m_DebugName = "ViewerInstanceIndices",
			  .m_Size = static_cast<u32>(instanceIndexBytes),
			  .m_Usage = BUFFER_USAGE_VERTEX }
		);

		return !core::IsNullHandle(viewer.m_Vertices) && !core::IsNullHandle(viewer.m_Indices) &&
			!core::IsNullHandle(viewer.m_InstanceBuffer) &&
			!core::IsNullHandle(viewer.m_InstanceIndexBuffer);
	}

	// Uploads the vertices, the indices and the default textures, and creates the model's image textures (into imageTextures).
	static bool UploadModelGeometryAndImages(
		ModelViewer& viewer,
		const ModelAsset& model,
		const core::Array<PackedVertex>& packedVertices,
		const std::vector<u32>& indices,
		jobs::JobSystem* jobs,
		const std::vector<PreparedModelImage>* prepared,
		std::vector<TextureHandle>& imageTextures
	)
	{
		Device& device = *viewer.m_Device;
		const std::vector<TextureRole> imageRoles = ClassifyModelImages(model);
		bool isUploaded = UploadToBuffer
		(
			device,
			viewer.m_Vertices,
			0,
			packedVertices.m_Items,
			static_cast<u32>(static_cast<u64>(packedVertices.m_Count) * sizeof(PackedVertex))
		);

		const std::vector<u8> indexBytes = PackIndices(indices, viewer.m_IndexType);
		isUploaded = UploadToBuffer
					 (
						 device,
						 viewer.m_Indices,
						 0,
						 indexBytes.data(),
						 static_cast<u32>(indexBytes.size())
					 ) &&
			isUploaded;
		// The default textures are uploaded again here (cheap) so they are on the GPU before the first draw.
		const u8 white[4] = { 255, 255, 255, 255 };
		const u8 flat[4] = { 128, 128, 255, 255 };
		isUploaded = UploadToTexture(device, viewer.m_DefaultWhite, white, 1, 1) && isUploaded;
		isUploaded = UploadToTexture(device, viewer.m_DefaultNormal, flat, 1, 1) && isUploaded;

		for (size_t i = 0; i < model.m_Images.size(); ++i)
		{
			const ModelImage& image = model.m_Images[i];

			if (!image.m_Rgba.empty())
			{
				const PreparedModelImage* const ready =
					prepared != nullptr && i < prepared->size() ? &(*prepared)[i] : nullptr;
				imageTextures[i] = CreateImageTexture(viewer, image, imageRoles[i], jobs, ready);
				viewer.m_ModelTextures.push_back(imageTextures[i]);
			}
		}

		return isUploaded;
	}

	// Textures that a slot does not fill read a neutral texture: flat for normal maps, white for everything else.
	static void FillMaterialTextures(
		const ModelViewer& viewer,
		const ModelAsset& model,
		const std::vector<TextureHandle>& imageTextures,
		u32 defaultSampler,
		ViewerMaterial& target,
		const ModelMaterial& source
	)
	{
		for (u32 slot = 0; slot < PBR_TEXTURE_SLOT_COUNT; ++slot)
		{
			const ModelTextureSlot& texture = PBRSlotOf(source, slot);
			const bool isNormal = slot == PBR_SLOT_NORMAL || slot == PBR_SLOT_CLEARCOAT_NORMAL;
			const bool hasImage = texture.m_Image != NO_INDEX &&
				texture.m_Image < imageTextures.size() &&
				!core::IsNullHandle(imageTextures[texture.m_Image]);

			const auto fallbackTexture = isNormal ? viewer.m_DefaultNormal : viewer.m_DefaultWhite;
			target.m_Textures[slot] = hasImage ? imageTextures[texture.m_Image] : fallbackTexture;
			target.m_Samplers[slot] =
				texture.m_Sampler < model.m_Samplers.size()
				? texture.m_Sampler
				: defaultSampler;
		}
	}

	// Creates the samplers and the viewer materials of the model; returns the index of the appended fallback material.
	static u32 BuildViewerMaterials(
		ModelViewer& viewer,
		const ModelAsset& model,
		const std::vector<TextureHandle>& imageTextures
	)
	{
		Device& device = *viewer.m_Device;

		// Samplers: one per glTF sampler of the file, then the default (repeat, linear, mips) for textures without one.
		for (const ModelSampler& source : model.m_Samplers)
		{
			viewer.m_Samplers.push_back(CreateViewerSampler(device, source));
		}

		const u32 defaultSampler = static_cast<u32>(viewer.m_Samplers.size());
		viewer.m_Samplers.push_back(CreateViewerSampler(device, ModelSampler{}));
		viewer.m_Materials.reserve(model.m_Materials.size() + 1);

		for (const ModelMaterial& source : model.m_Materials)
		{
			ViewerMaterial material;
			material.m_Constants = PackPBRMaterial(source);
			FillMaterialTextures(viewer, model, imageTextures, defaultSampler, material, source);
			material.m_AlphaMode = source.m_AlphaMode;
			material.m_IsDoubleSided = source.m_IsDoubleSided;
			material.m_IsTransmissive = source.m_TransmissionFactor > 0.0f;
			viewer.m_Materials.push_back(material);
		}

		// The material for primitives that name none: a neutral dielectric, so a file without materials looks reasonable (the glTF
		// default, white and fully metallic and rough, would be harsh).
		ModelMaterial neutral;
		neutral.m_Name = "default";
		neutral.m_BaseColor[0] = neutral.m_BaseColor[1] = neutral.m_BaseColor[2] = 0.8f;
		neutral.m_Metallic = 0.0f;
		neutral.m_Roughness = 0.5f;
		ViewerMaterial fallback;
		fallback.m_Constants = PackPBRMaterial(neutral);
		FillMaterialTextures(viewer, model, imageTextures, defaultSampler, fallback, neutral);
		const u32 fallbackIndex = static_cast<u32>(viewer.m_Materials.size());
		viewer.m_Materials.push_back(fallback);

		return fallbackIndex;
	}

	// One draw per model instance, from its primitive's slice.
	static void BuildViewerDraws(
		ModelViewer& viewer,
		const ModelAsset& model,
		const std::vector<ViewerDraw>& primitiveSlices,
		u32 fallbackIndex
	)
	{
		for (const ModelInstance& instance : model.m_Instances)
		{
			ViewerDraw draw = primitiveSlices[instance.m_Primitive];
			const u32 materialIndex = instance.m_Material != NO_INDEX
				? instance.m_Material
				: model.m_Primitives[instance.m_Primitive].m_Material;
			draw.m_Material = materialIndex != NO_INDEX && materialIndex < fallbackIndex
				? materialIndex
				: fallbackIndex;
			draw.m_WorldFromLocal = instance.m_WorldFromLocal;
			draw.m_WorldScale = core::MaxAxisScale(instance.m_WorldFromLocal);
			draw.m_LocalCenter =
				model.m_Primitives[instance.m_Primitive].m_Mesh.m_BoundingSphere.m_Center;
			draw.m_LocalRadius =
				model.m_Primitives[instance.m_Primitive].m_Mesh.m_BoundingSphere.m_Radius;
			draw.m_WorldCenter =
				core::TransformPoint(instance.m_WorldFromLocal, draw.m_LocalCenter);

			ComputeNormalRows(instance.m_WorldFromLocal, draw.m_NormalRows);
			viewer.m_Draws.push_back(draw);
		}
	}

	// Removes the replaced model's lights and adds the new model's.
	static void ReplaceModelLights(
		ModelViewer& viewer,
		const LoadedModel& oldModel,
		const ModelAsset& model
	)
	{
		for (const LightHandle light : oldModel.m_ModelLights)
		{
			RemoveLight(viewer.m_Lights, light);
		}

		for (const LightRecord& light : model.m_Lights)
		{
			const LightHandle handle = AddLight(viewer.m_Lights, light);

			if (!core::IsNullHandle(handle))
			{
				viewer.m_ModelLights.push_back(handle);
			}
		}
	}

	bool ViewerSetModel(
		ModelViewer& viewer,
		const ModelAsset& model,
		jobs::JobSystem* jobs,
		const std::vector<PreparedModelImage>* prepared,
		core::Allocator allocator
	)
	{
		PROFILE_ZONE("render::ViewerSetModel");
		Device& device = *viewer.m_Device;

		if (model.m_Instances.empty())
		{
			return false;
		}

		LoadedModel oldModel = MoveModel(viewer);
		const auto fail = [&]()
		{
			ReleaseModel(viewer);
			RestoreModel(viewer, std::move(oldModel));

			return false;
		};

		// One index buffer and one vertex buffer for all primitives; each primitive remembers its first index and vertex.
		core::Array<PackedVertex> packedVertices(allocator);
		core::Array<u32> baseVertices(allocator);

		if (!PackModelVertices(model, packedVertices, baseVertices))
		{
			return fail();
		}

		std::vector<u32> indices;
		std::vector<ViewerDraw> primitiveSlices(model.m_Primitives.size());
		// Indices count from their primitive's first vertex: the largest primitive decides the whole buffer's type.
		const size_t largestVertexCount =
			BuildModelIndices(viewer, model, baseVertices, indices, primitiveSlices);

		viewer.m_IndexType = ChooseIndexType(largestVertexCount);
		const u64 vertexBytes = static_cast<u64>(packedVertices.m_Count) * sizeof(PackedVertex);

		if (!CreateModelBuffers(viewer, model, vertexBytes, indices.size()))
		{
			return fail();
		}

		if (!BeginFrame(device))
		{
			return fail();
		}

		std::vector<TextureHandle> imageTextures(model.m_Images.size());
		bool isUploaded = UploadModelGeometryAndImages
		(
			viewer,
			model,
			packedVertices,
			indices,
			jobs,
			prepared,
			imageTextures
		);

		const u32 fallbackIndex = BuildViewerMaterials(viewer, model, imageTextures);
		BuildViewerDraws(viewer, model, primitiveSlices, fallbackIndex);
		isUploaded =
			UploadInstanceRows(device, viewer.m_InstanceBuffer, viewer.m_Draws) && isUploaded;
		viewer.m_IsInstanceBufferDirty = false;
		const bool isSubmitted = EndFrame(device, {}, nullptr);

		if (!isUploaded || !isSubmitted)
		{
			CORE_LOG_ERROR("render: the model's data did not reach the GPU");

			return fail();
		}

		ReplaceModelLights(viewer, oldModel, model);
		viewer.m_BoundingSphere = model.m_BoundingSphere;
		viewer.m_GrownBoundingSphere = viewer.m_BoundingSphere;
		++viewer.m_ContentRevision;
		DestroyModel(viewer, oldModel);

		return true;
	}

	bool ViewerSetEnvironment(ModelViewer& viewer, const BakedIBL& ibl)
	{
		PROFILE_ZONE("render::ViewerSetEnvironment");
		++viewer.m_ContentRevision;
		ReleaseEnvironment(viewer);
		EnvironmentTextures textures;

		if (!CreateEnvironmentTextures(*viewer.m_Device, ibl, textures))
		{
			return false;
		}

		viewer.m_SpecularCube = textures.m_SpecularCube;
		viewer.m_BackgroundCube = textures.m_BackgroundCube;
		viewer.m_BrdfLut = textures.m_BrdfLut;
		std::memcpy(viewer.m_ShIrradiance, ibl.m_ShIrradiance, sizeof viewer.m_ShIrradiance);
		viewer.m_SpecularMipCount = ibl.m_SpecularMipCount;

		return true;
	}

	void ViewerSetGraphMaterial(
		ModelViewer& viewer,
		material::ShaderService& service,
		u64 key,
		const std::string& materialHlsl,
		const std::vector<material::Vec4>& params,
		const std::vector<material::ParameterPlace>& parameterPlaces
	)
	{
		if (viewer.m_Device == nullptr)
		{
			SetMaterialCompileFailure(viewer.m_GraphCompile, "viewer has no render device");

			return;
		}

		std::string lighting;

		if (!platform::TryReadWholeFile
			(
				(viewer.m_ShaderDirectory + "/PBRLighting.hlsli").c_str(),
				lighting
			))
		{
			SetMaterialCompileFailure
			(
				viewer.m_GraphCompile,
				"PBRLighting.hlsli not found in the shader directory"
			);

			return;
		}

		// The frame constants of the viewer take fragment slot 1 here: slot 0 belongs to the generated MaterialParams block.
		const std::string text =
			"#define PRISMLAB_PBR_FRAME_REGISTER b1\n#define PRISMLAB_PBR_FRAME_BINDING 1\n" +
			lighting + MaterialTextureDeclarations() + materialHlsl + GRAPH_MATERIAL_WRAPPER_HLSL;
		const MaterialCompilePart part = { .m_EntryPoint = "PSGraph", .m_Profile = "ps_6_0" };
		SubmitMaterialCompile
		(
			viewer.m_GraphCompile,
			service,
			material::ShaderRequester::MODEL_VIEWER,
			key,
			MaterialShaderTarget(*viewer.m_Device),
			text,
			{ &part, 1 },
			params,
			parameterPlaces
		);
	}

	void ViewerSetGraphParameter(ModelViewer& viewer, u32 slot, const material::Vec4& value)
	{
		SetMaterialCompileParameter(viewer.m_GraphCompile, slot, value);
	}

	void ViewerUseGraphMaterial(ModelViewer& viewer, bool use)
	{
		viewer.m_UsesGraphMaterial = use;
	}

	void ViewerClearGraphTexture(ModelViewer& viewer, u32 slot)
	{
		if (viewer.m_Device == nullptr || slot >= MATERIAL_TEXTURE_SLOT_COUNT)
		{
			return;
		}

		++viewer.m_ContentRevision;
		DestroyTexture(*viewer.m_Device, viewer.m_GraphTextures[slot]);
		viewer.m_GraphTextures[slot] = TextureHandle{};
	}

	bool ViewerSetGraphTexture(
		ModelViewer& viewer,
		u32 slot,
		const u8* rgba,
		u32 width,
		u32 height,
		bool isSrgb
	)
	{
		if (viewer.m_Device == nullptr || rgba == nullptr || width == 0 || height == 0 ||
			slot >= MATERIAL_TEXTURE_SLOT_COUNT)
		{
			return false;
		}

		Device& device = *viewer.m_Device;
		const TextureHandle texture = CreateTexture
		(
			device,
			{
				.m_DebugName = "GraphTexture",
				.m_Width = width,
				.m_Height = height,
				.m_Format = isSrgb ? TextureFormat::RGBA8_SRGB : TextureFormat::RGBA8,
			}
		);

		if (core::IsNullHandle(texture))
		{
			return false;
		}

		// The slot keeps its previous texture until the new one is uploaded.
		if (!BeginFrame(device))
		{
			DestroyTexture(device, texture);

			return false;
		}

		const bool isUploaded = UploadToTexture(device, texture, rgba, width, height);
		const bool isEnded = EndFrame(device, {}, nullptr);

		if (!isUploaded || !isEnded)
		{
			DestroyTexture(device, texture);

			return false;
		}

		++viewer.m_ContentRevision;
		DestroyTexture(device, viewer.m_GraphTextures[slot]);
		viewer.m_GraphTextures[slot] = texture;

		return true;
	}

	MaterialProgramState ViewerPollGraphMaterial(ModelViewer& viewer)
	{
		if (!PollMaterialCompile(viewer.m_GraphCompile))
		{
			return viewer.m_GraphCompile.m_State;
		}

		// Something new to build from: now the blob is copied.
		material::ShaderResult result;

		if (!CopyMaterialCompileResults(viewer.m_GraphCompile, { &result, 1 }))
		{
			// changed since the poll: the next one starts over
			return viewer.m_GraphCompile.m_State;
		}

		Device& device = *viewer.m_Device;
		// Built beside the set in use, which stays until every new object exists (SwapGraphMaterialPipelines).
		GraphMaterialPipelines candidate;
		candidate.m_BlobHash = result.m_Hash;
		// The blob is already for this device backend, so it goes into both slots; CreateShader picks one.
		candidate.m_FragmentShader = CreateShader
		(
			device,
			{ .m_DebugName = "PSGraph",
			  .m_Stage = ShaderStage::FRAGMENT,
			  .m_EntryPoint = "PSGraph",
			  .m_Spirv = result.m_Blob.data(),
			  .m_SpirvSize = static_cast<u32>(result.m_Blob.size()),
			  .m_Dxil = result.m_Blob.data(),
			  .m_DxilSize = static_cast<u32>(result.m_Blob.size()),
			  .m_UniformBufferCount = 2,
			  .m_SamplerCount = VIEWER_TEXTURE_SLOT_COUNT }
		);

		GraphicsPipelineDesc model;
		model.m_DebugName = "pbr graph";
		model.m_ColorFormat = VIEWER_HDR_FORMAT;
		model.m_VertexShader = viewer.m_ModelVertexShader;
		model.m_FragmentShader = candidate.m_FragmentShader;
		FillModelVertexLayout(model);
		GraphicsPipelineHandle mirrored;

		if (!core::IsNullHandle(candidate.m_FragmentShader))
		{
			candidate.m_Pipeline = CreateGraphicsPipeline(device, model);
			model.m_IsFrontFaceClockwise = true;
			mirrored = CreateGraphicsPipeline(device, model);
			model.m_IsFrontFaceClockwise = false;
			model.m_IsBackFaceCullingEnabled = false;
			candidate.m_PipelineBothSides = CreateGraphicsPipeline(device, model);
		}

		// The mirrored pipeline belongs to the set: without it the candidate counts as incomplete and the previous set stays.
		if (core::IsNullHandle(mirrored))
		{
			DestroyGraphicsPipeline(device, candidate.m_Pipeline);
			candidate.m_Pipeline = {};
		}

		GraphMaterialPipelines retired;
		const bool isSwapped =
			SwapGraphMaterialPipelines(viewer.m_GraphPipelines, candidate, retired);

		if (isSwapped)
		{
			std::swap(viewer.m_GraphPipelineMirrored, mirrored);
		}

		DestroyGraphicsPipeline(device, mirrored); // the replaced one, or the candidate's
		// the replaced set, or the candidate's partial objects
		DestroyGraphMaterialPipelines(device, retired);

		FinishMaterialCompile
		(
			viewer.m_GraphCompile,
			{ &result, 1 },
			isSwapped,
			"pipeline creation failed (the previous material stays)"
		);

		return viewer.m_GraphCompile.m_State;
	}

	LightHandle ViewerAddLight(ModelViewer& viewer, const LightRecord& light)
	{
		return AddLight(viewer.m_Lights, light);
	}

	bool ViewerRemoveLight(ModelViewer& viewer, LightHandle handle)
	{
		std::erase(viewer.m_ModelLights, handle);

		return RemoveLight(viewer.m_Lights, handle);
	}

	void ViewerClearLights(ModelViewer& viewer)
	{
		ClearLights(viewer.m_Lights);
		viewer.m_ModelLights.clear();
	}

	void ViewerSetModelLightsEnabled(ModelViewer& viewer, bool isEnabled)
	{
		for (const LightHandle handle : viewer.m_ModelLights)
		{
			if (LightRecord* light = FindLight(viewer.m_Lights, handle))
			{
				light->m_IsEnabled = isEnabled;
			}
		}
	}

	bool ViewerSetShadowSettings(ModelViewer& viewer, const ShadowSettings& settings)
	{
		ShadowSettings clamped = settings;
		clamped.m_PcfRadius = std::min(clamped.m_PcfRadius, MAX_SHADOW_PCF_RADIUS);
		clamped.m_Resolution = std::clamp(clamped.m_Resolution, 64u, 8192u);

		if (clamped.m_Resolution != viewer.m_Shadow.m_Resolution)
		{
			Device& device = *viewer.m_Device;
			const TextureHandle resized = CreateTexture
			(
				device,
				{ .m_DebugName = "ViewerShadowMap",
				  .m_Width = clamped.m_Resolution,
				  .m_Height = clamped.m_Resolution,
				  .m_Format = TextureFormat::D16,
				  .m_IsSampledDepth = true }
			);

			if (core::IsNullHandle(resized))
			{
				return false;
			}

			DestroyTexture(device, viewer.m_ShadowMap);
			viewer.m_ShadowMap = resized;
		}

		viewer.m_Shadow = clamped;

		return true;
	}

	MaterialProgramState ViewerWaitGraphMaterial(ModelViewer& viewer)
	{
		if (viewer.m_GraphCompile.m_Service != nullptr)
		{
			material::WaitIdle(*viewer.m_GraphCompile.m_Service);
		}

		return ViewerPollGraphMaterial(viewer);
	}

	void ViewerSetBloom(ModelViewer& viewer, const ViewerBloomSettings& settings)
	{
		ViewerBloomSettings clamped = settings;
		clamped.m_Threshold = std::clamp(clamped.m_Threshold, 0.0f, BLOOM_MAX_THRESHOLD);
		clamped.m_Knee = std::clamp(clamped.m_Knee, BLOOM_MIN_KNEE, BLOOM_MAX_KNEE);
		clamped.m_Intensity = std::clamp(clamped.m_Intensity, 0.0f, BLOOM_MAX_INTENSITY);
		clamped.m_Scatter = std::clamp(clamped.m_Scatter, 0.0f, 1.0f);
		clamped.m_LevelCount = std::clamp(clamped.m_LevelCount, 1u, VIEWER_MAX_BLOOM_LEVELS);
		viewer.m_Bloom = clamped;
	}

	u32 ViewerBloomLevelCount(u32 width, u32 height, u32 requested)
	{
		const u32 shortEdge = std::min(width, height);
		u32 count = 0;

		// Level i has a short side of shortEdge >> (i + 1) texels.
		while (count < std::min(requested, VIEWER_MAX_BLOOM_LEVELS) &&
			   (shortEdge >> (count + 1)) >= BLOOM_MIN_LEVEL_EDGE)
		{
			++count;
		}

		return count;
	}

	u64 HashViewerPicture(const ModelViewer& viewer, const ViewerCamera& view)
	{
		// ModelViewer.h lists the inputs; an input added to ViewerRender is added there and here.
		const auto handleNumber = [](auto handle)
		{
			return (static_cast<u64>(handle.m_Index) << 32) | handle.m_Generation;
		};

		const bool usesGraphMaterial =
			viewer.m_UsesGraphMaterial && IsComplete(viewer.m_GraphPipelines);

		const u64 numbers[] =
		{
			viewer.m_Width,
			viewer.m_Height,
			viewer.m_ContentRevision,
			viewer.m_Draws.size(),
			viewer.m_UsesLods,
			std::bit_cast<u32>(viewer.m_LodMaxErrorPixels),
			usesGraphMaterial,
			viewer.m_GraphPipelines.m_BlobHash,
			handleNumber(viewer.m_GraphPipelines.m_Pipeline),
			handleNumber(viewer.m_GraphPipelines.m_PipelineBothSides),
			handleNumber(viewer.m_GraphPipelineMirrored),
			viewer.m_Shadow.m_IsEnabled,
			viewer.m_Shadow.m_Resolution,
			viewer.m_Shadow.m_PcfRadius,
			handleNumber(viewer.m_ColorTarget),
			handleNumber(viewer.m_ShadowMap),
			handleNumber(viewer.m_SpecularCube),
			handleNumber(viewer.m_BackgroundCube),
			handleNumber(viewer.m_BrdfLut),
			handleNumber(viewer.m_DefaultWhite),
			handleNumber(viewer.m_DefaultNormal),
			viewer.m_SpecularMipCount,
			viewer.m_Bloom.m_IsEnabled,
			viewer.m_Bloom.m_LevelCount,
			handleNumber(viewer.m_PostSampler),
		};

		u64 hash = core::HashBytes64(numbers, sizeof numbers);

		for (const TextureHandle texture : viewer.m_GraphTextures)
		{
			const u64 number[] = { handleNumber(texture) };
			hash = core::HashBytes64(number, sizeof number, hash);
		}

		const f32 values[] =
		{
			view.m_Yaw,
			view.m_Pitch,
			view.m_DistanceScale,
			view.m_FieldOfView,
			view.m_Exposure,
			view.m_EnvironmentRotation,
			view.m_BackgroundPeak,
			viewer.m_Shadow.m_DepthBiasTexels,
			viewer.m_Shadow.m_NormalBiasTexels,
			viewer.m_Bloom.m_Threshold,
			viewer.m_Bloom.m_Knee,
			viewer.m_Bloom.m_Intensity,
			viewer.m_Bloom.m_Scatter,
			viewer.m_BoundingSphere.m_Center.x,
			viewer.m_BoundingSphere.m_Center.y,
			viewer.m_BoundingSphere.m_Center.z,
			viewer.m_BoundingSphere.m_Radius,
		};

		hash = core::HashBytes64(values, sizeof values, hash);
		const std::vector<f32>& graphParameters = viewer.m_GraphCompile.m_Parameters;
		hash =
			core::HashBytes64(graphParameters.data(), graphParameters.size() * sizeof(f32), hash);

		// The rows are rows of floats without padding, and PackLights zeroes the unused ones.
		ShaderLights lights;
		PackLights(viewer.m_Lights, lights);
		const u64 lightCount[] = { lights.m_Count };
		hash = core::HashBytes64(lightCount, sizeof lightCount, hash);

		return core::HashBytes64(lights.m_Lights, sizeof lights.m_Lights, hash);
	}

} // namespace render

namespace
{
	// The camera passes of ViewerRender: the opaque scene, the transmission pass, and the blended surfaces.
	enum class DrawPass : u8
	{
		OPAQUE_PASS,
		TRANSMISSION,
		BLEND,
	};

	// What the passes of one ViewerRender share: the viewer, the constants of the frame and the frame graph textures the
	// passes create and read. It lives on ViewerRender's stack and the passes capture it by reference: they run in
	// ExecuteFrameGraph, before ViewerRender returns. The textures and names must stay here, not in the block that adds the passes
	// that use them (a Release-only crash otherwise: Debug keeps the dead stack slots intact).
	struct ViewerFrame
	{
		ViewerFrame(Device& device, ModelViewer& viewer)
			: m_Device(device)
			, m_Viewer(viewer)
			, m_Cost(viewer.m_FrameCost)
			, m_Graph(viewer.m_FrameGraph)
			, m_DrawLists(viewer.m_DrawLists)
		{
		}

		Device& m_Device;
		ModelViewer& m_Viewer;
		ViewerFrameCost& m_Cost;
		FrameGraph& m_Graph;
		ViewerDrawLists& m_DrawLists;
		core::Vec3 m_Eye = {};
		core::Mat4 m_ViewProjection = {};
		ViewConstantsVertex m_ViewConstants = {};
		FrameConstantsFragment m_FrameConstants = {};
		// The opaque scene of the transmission pass as the atlas texture (SceneColorAtlas.h) and what finds a pixel in it.
		TransmissionConstants m_TransmissionConstants = {};
		ViewerPostConstants m_PostConstants = {};
		ShadowFit m_ShadowFit;
		bool m_HasShadow = false;
		bool m_UsesGraphMaterial = false;
		u32 m_SceneLevelCount = 0;
		u32 m_BloomLevels = 0;
		FrameGraphTexture m_Target;
		FrameGraphTexture m_ShadowTexture;
		// created by the Viewer pass: the forward passes' linear light, input of the post passes
		FrameGraphTexture m_HdrColor;
		// created by the Viewer pass, loaded and tested (not written) by the Transparent pass
		FrameGraphTexture m_ViewerDepth;
		// The blurred chain of the opaque scene: level 1 is a 13-tap downsample of the scene, each next level one of the level
		// before (Post.hlsl PSSceneDown). Every level is a texture of its own: a render pass draws into one level of one texture.
		FrameGraphTexture m_SceneLevels[SCENE_COLOR_MAX_LEVELS];
		char m_SceneNames[SCENE_COLOR_MAX_LEVELS][24] = {};
		FrameGraphTexture m_SceneAtlas;
		char m_BloomNames[2][VIEWER_MAX_BLOOM_LEVELS][24] = {};
		FrameGraphTexture m_BloomDown[VIEWER_MAX_BLOOM_LEVELS];
		// the last level is its own down level: nothing coarser to add
		FrameGraphTexture m_BloomUp[VIEWER_MAX_BLOOM_LEVELS];
	};

	// Orbit camera: looks at the centre of the model's bounding sphere from a distance that fits it. Sets the eye, the
	// view-projection matrix and the vertex constants of the camera.
	void SetUpCamera(ViewerFrame& frame, const ViewerCamera& view)
	{
		const ModelViewer& viewer = frame.m_Viewer;
		CORE_ASSERT_MESSAGE
		(
			viewer.m_Width != 0 && viewer.m_Height != 0,
			"the viewer picture has no size"
		);

		const f32 radius = std::fmax(viewer.m_BoundingSphere.m_Radius, 1e-3f);
		const f32 grownExtent =
			core::Length(viewer.m_GrownBoundingSphere.m_Center - viewer.m_BoundingSphere.m_Center) +
			viewer.m_GrownBoundingSphere.m_Radius;
		const f32 distance =
			radius / std::sin(view.m_FieldOfView * 0.5f) * FIT_MARGIN * view.m_DistanceScale;
		const core::Vec3 orbitCenter = viewer.m_BoundingSphere.m_Center;
		const core::Vec3 eye = orbitCenter +
			core::Vec3{ .x = std::cos(view.m_Pitch) * std::sin(view.m_Yaw),
						.y = std::sin(view.m_Pitch),
						.z = std::cos(view.m_Pitch) * std::cos(view.m_Yaw) } *
				distance;
		const f32 aspect = static_cast<f32>(viewer.m_Width) / static_cast<f32>(viewer.m_Height);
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
		frame.m_ViewConstants.m_InverseViewProjection = InvertMatrix(viewProjection);
	}

	// The fragment constants of the frame: camera, exposure, irradiance, direct lights, and the shadow of the first
	// shadow-casting directional light (also sets whether the frame has a shadow).
	void FillFrameConstants(ViewerFrame& frame, const ViewerCamera& view)
	{
		ModelViewer& viewer = frame.m_Viewer;
		CORE_ASSERT_MESSAGE(viewer.m_SpecularMipCount >= 1, "the environment has no specular mip");

		FrameConstantsFragment& frameConstants = frame.m_FrameConstants;
		frameConstants.m_CameraPosition[0] = frame.m_Eye.x;
		frameConstants.m_CameraPosition[1] = frame.m_Eye.y;
		frameConstants.m_CameraPosition[2] = frame.m_Eye.z;
		std::memcpy(frameConstants.m_Sh, viewer.m_ShIrradiance, sizeof frameConstants.m_Sh);
		frameConstants.m_ExposureAndSpecularMip[0] = view.m_Exposure;
		frameConstants.m_ExposureAndSpecularMip[1] =
			static_cast<f32>(viewer.m_SpecularMipCount - 1);

		frameConstants.m_ExposureAndSpecularMip[2] = view.m_EnvironmentRotation;
		frameConstants.m_ExposureAndSpecularMip[3] = view.m_BackgroundPeak;
		// Direct lights and the shadow map of the first shadow-casting directional light.
		ShaderLights lights;
		PackLights(viewer.m_Lights, lights);
		std::memcpy(frameConstants.m_Lights, lights.m_Lights, sizeof frameConstants.m_Lights);
		frameConstants.m_LightInfo[0] = static_cast<f32>(lights.m_Count);
		frameConstants.m_LightInfo[1] = static_cast<f32>(viewer.m_Shadow.m_PcfRadius);
		ShadowFit shadowFit;

		if (viewer.m_Shadow.m_IsEnabled)
		{
			if (const LightRecord* caster = FindLight(viewer.m_Lights, lights.m_ShadowCaster))
			{
				shadowFit = FitDirectionalShadow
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
			frameConstants.m_ShadowParameters[0] =
				ShadowDepthBias(viewer.m_Shadow.m_DepthBiasTexels, shadowFit);

			frameConstants.m_ShadowParameters[1] =
				viewer.m_Shadow.m_NormalBiasTexels * shadowFit.m_WorldUnitsPerTexel;
			frameConstants.m_ShadowParameters[2] = 1.0f / static_cast<f32>(shadowFit.m_Resolution);

			frameConstants.m_ShadowParameters[3] = 1.0f;
		}
	}

	// What the shadow pass has put in place so far.
	struct ShadowPassState
	{
		bool m_IsMaskPipelineBound = false;
		bool m_IsAnyPipelineBound = false;
		u32 m_BoundMaterial = NO_BOUND_MATERIAL; // of the masked batches
	};

	// Binds the pipeline a shadow batch needs when it is not the bound one, with the pushes that belong to the bind.
	void BindShadowBatchPipeline(
		ViewerFrame& frame,
		const ViewConstantsVertex& shadowView,
		const ViewerDrawBatch& batch,
		ShadowPassState& state
	)
	{
		Device& device = frame.m_Device;
		const ModelViewer& viewer = frame.m_Viewer;
		const bool isMasked = batch.m_IsMasked;

		if (state.m_IsAnyPipelineBound && isMasked == state.m_IsMaskPipelineBound)
		{
			return;
		}

		BindGraphicsPipeline
		(
			device,
			isMasked ? viewer.m_ShadowMaskPipeline : viewer.m_ShadowPipeline
		);

		if (!state.m_IsAnyPipelineBound)
		{
			// Once for the pass: a push or binding lasts until the pass ends (Device.h), also across
			// pipelines.
			PushVertexConstants
			(
				device,
				frame.m_Cost,
				VERTEX_UNIFORM_SLOT_VIEW,
				&shadowView,
				sizeof shadowView
			);

			BindVertexStorageBuffers
			(
				device,
				VERTEX_STORAGE_SLOT_INSTANCES,
				&viewer.m_InstanceBuffer,
				1
			);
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

	// The alpha test of a masked shadow batch reads its material's base colour texture, alpha factor and cutoff.
	void BindShadowMaskMaterial(
		ViewerFrame& frame,
		const ViewerDrawBatch& batch,
		ShadowPassState& state
	)
	{
		const ModelViewer& viewer = frame.m_Viewer;
		CORE_ASSERT(batch.m_Material < viewer.m_Materials.size());
		state.m_BoundMaterial = batch.m_Material;
		const ViewerMaterial& material = viewer.m_Materials[batch.m_Material];
		PushFragmentConstants
		(
			frame.m_Device,
			frame.m_Cost,
			FRAGMENT_UNIFORM_SLOT_MATERIAL,
			&material.m_Constants,
			sizeof material.m_Constants
		);

		const TextureHandle base = material.m_Textures[PBR_SLOT_BASE_COLOR];
		const SamplerHandle sampler = viewer.m_Samplers[material.m_Samplers[PBR_SLOT_BASE_COLOR]];
		BindFragmentTextures(frame.m_Device, 0, &base, &sampler, 1);
	}

	// Records the shadow casters into the shadow map: unmasked batches first, then the masked ones grouped by material.
	void RecordShadowPass(ViewerFrame& frame)
	{
		Device& device = frame.m_Device;
		const ModelViewer& viewer = frame.m_Viewer;
		BindIndexBuffer(device, viewer.m_Indices, viewer.m_IndexType);
		BindModelVertexStreams(device, viewer);
		ViewConstantsVertex shadowView = {};
		// the light is the camera of this pass
		shadowView.m_ViewProjection = frame.m_ShadowFit.m_ViewProjection;
		ShadowPassState state;

		// Unmasked batches first, then the masked ones grouped by material (BuildViewerDrawBatchesSystem).
		for (const ViewerDrawBatch& batch : frame.m_DrawLists.m_ShadowBatches)
		{
			BindShadowBatchPipeline(frame, shadowView, batch, state);

			if (batch.m_IsMasked && batch.m_Material != state.m_BoundMaterial)
			{
				BindShadowMaskMaterial(frame, batch, state);
			}

			DrawIndexed
			(
				device,
				batch.m_IndexCount,
				batch.m_InstanceCount,
				batch.m_FirstIndex,
				batch.m_BaseVertex,
				batch.m_FirstInstance
			);

			++frame.m_Cost.m_DrawCalls;
		}
	}

	// Imports the shadow map and adds the pass that renders the casters into it.
	void AddShadowPass(ViewerFrame& frame)
	{
		CORE_ASSERT(frame.m_HasShadow);
		const ShadowFit& shadowFit = frame.m_ShadowFit;
		frame.m_ShadowTexture = ImportTexture
		(
			frame.m_Graph,
			{ .m_DebugName = "ViewerShadowMap",
			  .m_Width = shadowFit.m_Resolution,
			  .m_Height = shadowFit.m_Resolution,
			  .m_Format = TextureFormat::D16 },
			false,
			PackTextureHandle(frame.m_Viewer.m_ShadowMap)
		);

		AddPass
		(
			frame.m_Graph,
			"Shadow",
			[&frame](FrameGraphPassBuilder& builder)
			{
				FrameGraphAttachmentDesc depthDecl = { .m_HasClear = true };
				depthDecl.m_ClearValue.m_Value[0] = 1.0f;
				WriteDepthAttachment(builder, frame.m_ShadowTexture, depthDecl);
			},
			[&frame](const FrameGraphPassContext&)
			{
				RecordShadowPass(frame);
			}
		);
	}

	// Resets the frame graph, imports the colour target as its output and adds the shadow pass when the frame has a shadow.
	void BeginFrameGraph(ViewerFrame& frame)
	{
		const ModelViewer& viewer = frame.m_Viewer;
		ResetFrameGraph(frame.m_Graph);
		frame.m_Target = ImportTexture
		(
			frame.m_Graph,
			{ .m_DebugName = "ViewerColor",
			  .m_Width = viewer.m_Width,
			  .m_Height = viewer.m_Height,
			  .m_Format = TextureFormat::RGBA8 },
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
	void BuildFrameDrawLists(ViewerFrame& frame, const ViewerCamera& view)
	{
		const ModelViewer& viewer = frame.m_Viewer;
		// Pixels one world unit covers at distance 1, for the level of detail choice.
		const f32 lodPixelsPerWorldUnit =
			static_cast<f32>(viewer.m_Height) / (2.0f * std::tan(view.m_FieldOfView * 0.5f));

		const f64 drawListStart = GetTimeInSeconds();
		const core::Frustum cameraFrustum = core::ExtractFrustum(frame.m_ViewProjection);
		ViewerDrawLists& drawLists = frame.m_DrawLists;
		BuildViewerDrawListsSystem
		(
			drawLists,
			viewer.m_Draws,
			viewer.m_Materials,
			frame.m_UsesGraphMaterial,
			frame.m_Eye,
			&cameraFrustum
		);

		// The level of detail of every listed draw, then the instanced batches of the three passes.
		drawLists.m_DrawRanges.resize(viewer.m_Draws.size());

		for (const std::vector<u32>* order :
			 { &drawLists.m_OpaqueDraws, &drawLists.m_TransmissionDraws, &drawLists.m_BlendDraws })
		{
			for (const u32 drawIndex : *order)
			{
				CORE_ASSERT(drawIndex < viewer.m_Draws.size());
				drawLists.m_DrawRanges[drawIndex] = ChooseDrawRange
				(
					viewer,
					viewer.m_Draws[drawIndex],
					frame.m_Eye,
					lodPixelsPerWorldUnit
				);
			}
		}

		BuildViewerDrawBatchesSystem
		(
			drawLists,
			viewer.m_Draws,
			viewer.m_Materials,
			frame.m_UsesGraphMaterial,
			frame.m_HasShadow
		);

		frame.m_Cost.m_DrawListMs = GetMilliseconds(drawListStart, GetTimeInSeconds());
	}

	// The frame's instance rows go into the upload ring now and reach the GPU in one copy pass before the graph runs
	// (FlushUploads in FinishFrame). The transforms go again only after ViewerSetInstanceTransforms changed them.
	void UploadFrameInstances(ViewerFrame& frame)
	{
		ModelViewer& viewer = frame.m_Viewer;
		Device& device = frame.m_Device;

		if (viewer.m_IsInstanceBufferDirty)
		{
			if (UploadInstanceRows(device, viewer.m_InstanceBuffer, viewer.m_Draws))
			{
				viewer.m_IsInstanceBufferDirty = false;
			}
			else
			{
				CORE_LOG_ERROR
				(
					"render: the instance transforms could not be uploaded, this frame draws stale ones"
				);
			}
		}

		const ViewerDrawLists& drawLists = frame.m_DrawLists;
		const u32 instanceIndexBytes =
			static_cast<u32>(drawLists.m_InstanceIndices.size() * sizeof(u32));

		if (instanceIndexBytes != 0 &&
			!UploadToBuffer
			(
				device,
				viewer.m_InstanceIndexBuffer,
				0,
				drawLists.m_InstanceIndices.data(),
				instanceIndexBytes
			))
		{
			CORE_LOG_ERROR
			(
				"render: the instance index list could not be uploaded, this frame draws stale instances"
			);
		}
	}

	// The shadow map alone needs a sampler of the viewer; the other slots keep what `samplers` holds.
	void FillEnvironmentBindings(
		const ModelViewer& viewer,
		TextureHandle* bindings,
		SamplerHandle* samplers
	)
	{
		CORE_ASSERT(bindings != nullptr && samplers != nullptr);
		bindings[SAMPLER_SLOT_SPECULAR] = viewer.m_SpecularCube;
		bindings[SAMPLER_SLOT_BRDF] = viewer.m_BrdfLut;
		bindings[SAMPLER_SLOT_SHADOW] = viewer.m_ShadowMap;
		samplers[SAMPLER_SLOT_SHADOW] = viewer.m_ShadowSampler;
	}

	// The opaque scene of the transmission pass as the atlas texture (SceneColorAtlas.h) and what finds a pixel in it.
	void FillTransmissionConstants(ViewerFrame& frame)
	{
		const ModelViewer& viewer = frame.m_Viewer;
		frame.m_SceneLevelCount = SceneColorLevelCount(viewer.m_Width, viewer.m_Height);
		TransmissionConstants& constants = frame.m_TransmissionConstants;
		constants.m_ViewProjection = frame.m_ViewProjection;
		constants.m_Picture[0] = static_cast<f32>(viewer.m_Width);
		constants.m_Picture[1] = static_cast<f32>(viewer.m_Height);
		constants.m_Picture[2] = static_cast<f32>(frame.m_SceneLevelCount);
	}

	// What a camera pass records its batches with: the pass kind, its three pipelines and, for a graph material, the textures
	// every draw samples.
	struct CameraPassState
	{
		DrawPass m_DrawPass = DrawPass::OPAQUE_PASS;
		bool m_IsBlendPass = false;
		bool m_IsTransmissionPass = false;
		// With a ready graph material every draw uses its pipelines (frame constants in fragment slot 1, its parameter block
		// in slot 0, material textures in samplers 0..3); otherwise the model's own materials and pipelines.
		bool m_IsGraphDraw = false;
		u32 m_FrameSlot = FRAGMENT_UNIFORM_SLOT_FRAME;
		TextureHandle m_SceneAtlas;
		GraphicsPipelineHandle m_SingleSided;
		GraphicsPipelineHandle m_Mirrored;
		GraphicsPipelineHandle m_DoubleSided;
		// Every draw of a graph material samples the same textures: its slots that hold one, white in the others.
		TextureHandle m_GraphBindings[VIEWER_TEXTURE_SLOT_COUNT];
		SamplerHandle m_GraphSamplers[VIEWER_TEXTURE_SLOT_COUNT] = {};
	};

	// The graph material's pipeline, or the one of the pass kind.
	GraphicsPipelineHandle PickPassPipeline(
		const CameraPassState& state,
		GraphicsPipelineHandle graph,
		GraphicsPipelineHandle transmission,
		GraphicsPipelineHandle blend,
		GraphicsPipelineHandle opaque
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
	void ChoosePassPipelines(
		const ModelViewer& viewer,
		bool isGraphDraw,
		DrawPass drawPass,
		CameraPassState& state
	)
	{
		state.m_DrawPass = drawPass;
		state.m_IsBlendPass = drawPass != DrawPass::OPAQUE_PASS;
		state.m_IsTransmissionPass = drawPass == DrawPass::TRANSMISSION;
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

		state.m_FrameSlot = isGraphDraw ? GRAPH_UNIFORM_SLOT_FRAME : FRAGMENT_UNIFORM_SLOT_FRAME;
	}

	// The textures a graph material's draws sample: the slots that hold a texture, white in the others, plus the environment.
	void FillGraphMaterialBindings(
		Device& device,
		const ModelViewer& viewer,
		CameraPassState& state
	)
	{
		for (u32 slot = 0; slot < PBR_CORE_TEXTURE_COUNT; ++slot)
		{
			const bool hasTexture = slot < MATERIAL_TEXTURE_SLOT_COUNT &&
				core::FindHandlePoolItem(device.m_Textures, viewer.m_GraphTextures[slot]) !=
					nullptr;
			state.m_GraphBindings[slot] =
				hasTexture ? viewer.m_GraphTextures[slot] : viewer.m_DefaultWhite;
		}

		FillEnvironmentBindings(viewer, state.m_GraphBindings, state.m_GraphSamplers);
	}

	// The start of a camera pass: its buffers, its first pipeline and, for the blend pass, the camera.
	void BeginCameraPass(
		ViewerFrame& frame,
		DrawPass drawPass,
		TextureHandle sceneAtlas,
		CameraPassState& state
	)
	{
		Device& device = frame.m_Device;
		const ModelViewer& viewer = frame.m_Viewer;
		BindIndexBuffer(device, viewer.m_Indices, viewer.m_IndexType);
		BindModelVertexStreams(device, viewer);
		ChoosePassPipelines(viewer, frame.m_UsesGraphMaterial, drawPass, state);
		state.m_SceneAtlas = sceneAtlas;

		if (state.m_IsGraphDraw)
		{
			FillGraphMaterialBindings(device, viewer, state);
		}

		BindGraphicsPipeline(device, state.m_SingleSided);
		BindVertexStorageBuffers
		(
			device,
			VERTEX_STORAGE_SLOT_INSTANCES,
			&viewer.m_InstanceBuffer,
			1
		);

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

	// The pipeline of a batch's variant.
	GraphicsPipelineHandle WantedPipeline(
		const CameraPassState& state,
		ViewerPipelineVariant variant
	)
	{
		if (variant == ViewerPipelineVariant::DOUBLE_SIDED)
		{
			return state.m_DoubleSided;
		}

		if (variant == ViewerPipelineVariant::MIRRORED)
		{
			return state.m_Mirrored;
		}

		return state.m_SingleSided;
	}

	// The pushes and bindings that go with a pipeline bind: the frame data, the transmission data, the graph material.
	void PushPipelineBindData(ViewerFrame& frame, const CameraPassState& state)
	{
		Device& device = frame.m_Device;
		PushFragmentConstants
		(
			device,
			frame.m_Cost,
			state.m_FrameSlot,
			&frame.m_FrameConstants,
			sizeof frame.m_FrameConstants
		);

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

			BindFragmentTextures
			(
				device,
				0,
				state.m_GraphBindings,
				state.m_GraphSamplers,
				VIEWER_TEXTURE_SLOT_COUNT
			);
		}
	}

	// A model material's constants, its textures with their own samplers, the environment, and in the transmission pass the
	// opaque scene.
	void BindModelMaterial(
		ViewerFrame& frame,
		const CameraPassState& state,
		const ViewerMaterial& material
	)
	{
		Device& device = frame.m_Device;
		const ModelViewer& viewer = frame.m_Viewer;
		PushFragmentConstants
		(
			device,
			frame.m_Cost,
			FRAGMENT_UNIFORM_SLOT_MATERIAL,
			&material.m_Constants,
			sizeof material.m_Constants
		);

		TextureHandle bindings[PBR_TRANSMISSION_SAMPLER_COUNT];
		// an empty one: the texture's own sampler
		SamplerHandle samplers[PBR_TRANSMISSION_SAMPLER_COUNT] = {};

		for (u32 slot = 0; slot < PBR_TEXTURE_SLOT_COUNT; ++slot)
		{
			bindings[PBRRegisterOfSlot(slot)] = material.m_Textures[slot];
			samplers[PBRRegisterOfSlot(slot)] = viewer.m_Samplers[material.m_Samplers[slot]];
		}

		FillEnvironmentBindings(viewer, bindings, samplers);

		if (state.m_IsTransmissionPass)
		{
			bindings[PBR_SCENE_COLOR_REGISTER] = state.m_SceneAtlas;
			samplers[PBR_SCENE_COLOR_REGISTER] = viewer.m_PostSampler;
		}

		BindFragmentTextures
		(
			device,
			0,
			bindings,
			samplers,
			state.m_IsTransmissionPass ? PBR_TRANSMISSION_SAMPLER_COUNT
				: PBR_MODEL_SAMPLER_COUNT
		);
	}

	// Records the batches of a camera pass: model materials (constants, PBR_TEXTURE_SLOT_COUNT textures with their own samplers) or the graph
	// material. The camera goes in once per pass (the background's push serves the opaque draws), the frame data once per
	// pipeline bind, a model material only when a batch has another one than the batch before, the graph material's
	// textures once; the instance transforms come from the instance buffer, bound once. Pushes and bindings last until the
	// render pass ends (Device.h), also across a pipeline change, so what a batch skips is still in place.
	void RecordCameraPass(
		ViewerFrame& frame,
		const std::vector<ViewerDrawBatch>& batches,
		DrawPass drawPass,
		TextureHandle sceneAtlas = {}
	)
	{
		Device& device = frame.m_Device;
		const ModelViewer& viewer = frame.m_Viewer;
		// the camera is pushed again: the pass stands alone
		CameraPassState state;
		BeginCameraPass(frame, drawPass, sceneAtlas, state);
		GraphicsPipelineHandle boundPipeline = state.m_SingleSided;
		bool pipelineChanged = true;
		u32 boundMaterial = NO_BOUND_MATERIAL;

		for (const ViewerDrawBatch& batch : batches)
		{
			CORE_ASSERT(batch.m_Material < viewer.m_Materials.size());
			const ViewerMaterial& material = viewer.m_Materials[batch.m_Material];
			const GraphicsPipelineHandle wantedPipeline = WantedPipeline(state, batch.m_Variant);

			if (wantedPipeline != boundPipeline)
			{
				boundPipeline = wantedPipeline;
				BindGraphicsPipeline(device, boundPipeline);
				pipelineChanged = true;
			}

			if (pipelineChanged)
			{
				PushPipelineBindData(frame, state);
				pipelineChanged = false;
			}

			if (!state.m_IsGraphDraw && batch.m_Material != boundMaterial)
			{
				boundMaterial = batch.m_Material;
				BindModelMaterial(frame, state, material);
			}

			DrawIndexed
			(
				device,
				batch.m_IndexCount,
				batch.m_InstanceCount,
				batch.m_FirstIndex,
				batch.m_BaseVertex,
				batch.m_FirstInstance
			);

			++frame.m_Cost.m_DrawCalls;
		}
	}

	// The environment as the background: one triangle over the whole target, no depth.
	void RecordBackground(ViewerFrame& frame)
	{
		Device& device = frame.m_Device;
		const ModelViewer& viewer = frame.m_Viewer;
		TextureHandle bindings[VIEWER_TEXTURE_SLOT_COUNT];

		for (u32 slot = 0; slot < VIEWER_TEXTURE_SLOT_COUNT; ++slot)
		{
			bindings[slot] = viewer.m_DefaultWhite;
		}

		SamplerHandle samplers[VIEWER_TEXTURE_SLOT_COUNT] = {};
		FillEnvironmentBindings(viewer, bindings, samplers);

		if (!core::IsNullHandle(viewer.m_BackgroundCube))
		{
			// the backdrop's own, larger, unfiltered cube
			bindings[SAMPLER_SLOT_SPECULAR] = viewer.m_BackgroundCube;
		}

		BindGraphicsPipeline(device, viewer.m_BackgroundPipeline);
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

		BindFragmentTextures(device, 0, bindings, samplers, VIEWER_TEXTURE_SLOT_COUNT);
		Draw(device, 3, 1, 0, 0);
		++frame.m_Cost.m_DrawCalls;
	}

	// Declares what the Viewer pass reads and creates: the HDR colour and the depth, both cleared.
	void DeclareViewerPass(ViewerFrame& frame, FrameGraphPassBuilder& builder)
	{
		const ModelViewer& viewer = frame.m_Viewer;

		if (frame.m_HasShadow)
		{
			SampleTexture(builder, frame.m_ShadowTexture);
		}

		FrameGraphAttachmentDesc colorDecl = { .m_HasClear = true };

		for (u32 c = 0; c < 4; ++c)
		{
			colorDecl.m_ClearValue.m_Value[c] = VIEWER_CLEAR_COLOR[c];
		}

		frame.m_HdrColor = CreateTransientTexture
		(
			builder,
			{ .m_DebugName = "ViewerHdr",
			  .m_Width = viewer.m_Width,
			  .m_Height = viewer.m_Height,
			  .m_Format = VIEWER_HDR_FORMAT }
		);

		WriteColorAttachment(builder, frame.m_HdrColor, colorDecl);
		frame.m_ViewerDepth = CreateTransientTexture
		(
			builder,
			{ .m_DebugName = "ViewerDepth",
			  .m_Width = viewer.m_Width,
			  .m_Height = viewer.m_Height,
			  .m_Format = TextureFormat::D32F }
		);

		FrameGraphAttachmentDesc depthDecl = { .m_HasClear = true };
		depthDecl.m_ClearValue.m_Value[0] = 1.0f;
		WriteDepthAttachment(builder, frame.m_ViewerDepth, depthDecl);
	}

	// The Viewer pass: the background, then the opaque and alpha-masked instances.
	void AddViewerPass(ViewerFrame& frame)
	{
		AddPass
		(
			frame.m_Graph,
			"Viewer",
			[&frame](FrameGraphPassBuilder& builder)
			{
				DeclareViewerPass(frame, builder);
			},
			[&frame](const FrameGraphPassContext&)
			{
				// 1. The environment as the background: one triangle over the whole target, no depth.
				RecordBackground(frame);
				// 2. The opaque and alpha-masked instances: one instanced draw per batch.
				RecordCameraPass(frame, frame.m_DrawLists.m_OpaqueBatches, DrawPass::OPAQUE_PASS);
			}
		);
	}

	// A fullscreen draw of a pass that blurs and packs the opaque scene: pipeline, constants (the first texture's texel size
	// in m_Texel) and its textures, all with the post sampler.
	void RecordSceneCopy(
		ViewerFrame& frame,
		GraphicsPipelineHandle pipeline,
		ViewerPostConstants constants,
		u32 sourceWidth,
		u32 sourceHeight,
		const TextureHandle (&textures)[SCENE_ATLAS_SAMPLER_COUNT],
		u32 textureCount
	)
	{
		constants.m_Texel[0] = 1.0f / static_cast<f32>(sourceWidth);
		constants.m_Texel[1] = 1.0f / static_cast<f32>(sourceHeight);
		SamplerHandle samplers[SCENE_ATLAS_SAMPLER_COUNT];

		for (SamplerHandle& sampler : samplers)
		{
			sampler = frame.m_Viewer.m_PostSampler;
		}

		BindGraphicsPipeline(frame.m_Device, pipeline);
		PushFragmentConstants(frame.m_Device, frame.m_Cost, 0, &constants, sizeof constants);
		BindFragmentTextures(frame.m_Device, 0, textures, samplers, textureCount);
		Draw(frame.m_Device, 3, 1, 0, 0);
		++frame.m_Cost.m_PostPasses;
	}

	// Declares a scene chain level: it samples the level before and creates its own texture.
	void DeclareSceneDown(ViewerFrame& frame, FrameGraphPassBuilder& builder, u32 level)
	{
		CORE_ASSERT(level >= 1 && level < SCENE_COLOR_MAX_LEVELS);
		const ModelViewer& viewer = frame.m_Viewer;
		SampleTexture(builder, level == 1 ? frame.m_HdrColor : frame.m_SceneLevels[level - 1]);
		std::snprintf
		(
			frame.m_SceneNames[level],
			sizeof frame.m_SceneNames[level],
			"ViewerSceneLevel%u",
			level
		);

		frame.m_SceneLevels[level] = CreateTransientTexture
		(
			builder,
			{ .m_DebugName = frame.m_SceneNames[level],
			  .m_Width = SceneColorLevelExtent(viewer.m_Width, level),
			  .m_Height = SceneColorLevelExtent(viewer.m_Height, level),
			  .m_Format = VIEWER_HDR_FORMAT }
		);

		WriteColorAttachment(builder, frame.m_SceneLevels[level], {});
	}

	// Records a scene chain level: a 13-tap downsample of the level before.
	void RecordSceneDown(ViewerFrame& frame, const FrameGraphPassContext& context, u32 level)
	{
		const ModelViewer& viewer = frame.m_Viewer;
		TextureHandle textures[SCENE_ATLAS_SAMPLER_COUNT] = {};
		textures[0] = ResolveGraphTexture
		(
			context,
			level == 1 ? frame.m_HdrColor : frame.m_SceneLevels[level - 1]
		);

		RecordSceneCopy
		(
			frame,
			viewer.m_SceneDownPipeline,
			ViewerPostConstants{},
			SceneColorLevelExtent(viewer.m_Width, level - 1),
			SceneColorLevelExtent(viewer.m_Height, level - 1),
			textures,
			1
		);
	}

	// Declares the atlas pass: it samples the scene and every chain level and creates the atlas texture.
	void DeclareSceneAtlas(ViewerFrame& frame, FrameGraphPassBuilder& builder)
	{
		const ModelViewer& viewer = frame.m_Viewer;
		SampleTexture(builder, frame.m_HdrColor);

		for (u32 level = 1; level < frame.m_SceneLevelCount; ++level)
		{
			SampleTexture(builder, frame.m_SceneLevels[level]);
		}

		frame.m_SceneAtlas = CreateTransientTexture
		(
			builder,
			{ .m_DebugName = "ViewerSceneAtlas",
			  .m_Width = SceneColorAtlasWidth(viewer.m_Width),
			  .m_Height = viewer.m_Height,
			  .m_Format = VIEWER_HDR_FORMAT }
		);

		WriteColorAttachment(builder, frame.m_SceneAtlas, {});
	}

	// Records the atlas pass: the scene and its chain levels packed into one texture.
	void RecordSceneAtlas(ViewerFrame& frame, const FrameGraphPassContext& context)
	{
		const ModelViewer& viewer = frame.m_Viewer;
		// A slot of a level this picture has no use for reads the scene again: every slot must hold a texture.
		const TextureHandle scene = ResolveGraphTexture(context, frame.m_HdrColor);
		TextureHandle textures[SCENE_ATLAS_SAMPLER_COUNT];

		for (u32 slot = 0; slot < SCENE_ATLAS_SAMPLER_COUNT; ++slot)
		{
			textures[slot] = scene;
		}

		for (u32 level = 1; level < frame.m_SceneLevelCount; ++level)
		{
			textures[SCENE_ATLAS_FIRST_LEVEL_SLOT + level - 1] =
				ResolveGraphTexture(context, frame.m_SceneLevels[level]);
		}

		ViewerPostConstants constants = {};
		constants.m_Threshold[0] = static_cast<f32>(viewer.m_Width);
		constants.m_Threshold[1] = static_cast<f32>(viewer.m_Height);
		constants.m_Threshold[2] = static_cast<f32>(frame.m_SceneLevelCount);
		RecordSceneCopy
		(
			frame,
			viewer.m_SceneAtlasPipeline,
			constants,
			viewer.m_Width,
			viewer.m_Height,
			textures,
			SCENE_ATLAS_SAMPLER_COUNT
		);
	}

	// The passes that blur the opaque scene and pack it into the atlas, then the transmission pass: same colour and depth
	// attachments, loaded; the surfaces refract the atlas of the opaque scene.
	void AddTransmissionPasses(ViewerFrame& frame)
	{
		CORE_ASSERT(frame.m_SceneLevelCount <= SCENE_COLOR_MAX_LEVELS);

		for (u32 level = 1; level < frame.m_SceneLevelCount; ++level)
		{
			AddPass
			(
				frame.m_Graph,
				"SceneDown",
				[&frame, level](FrameGraphPassBuilder& builder)
				{
					DeclareSceneDown(frame, builder, level);
				},
				[&frame, level](const FrameGraphPassContext& context)
				{
					RecordSceneDown(frame, context, level);
				}
			);
		}

		AddPass
		(
			frame.m_Graph,
			"SceneAtlas",
			[&frame](FrameGraphPassBuilder& builder)
			{
				DeclareSceneAtlas(frame, builder);
			},
			[&frame](const FrameGraphPassContext& context)
			{
				RecordSceneAtlas(frame, context);
			}
		);

		// The transmission pass: same colour and depth attachments, loaded; the surfaces refract the atlas of the opaque scene.
		AddPass
		(
			frame.m_Graph,
			"Transmission",
			[&frame](FrameGraphPassBuilder& builder)
			{
				if (frame.m_HasShadow)
				{
					SampleTexture(builder, frame.m_ShadowTexture);
				}

				SampleTexture(builder, frame.m_SceneAtlas);
				WriteColorAttachment(builder, frame.m_HdrColor, { .m_KeepsContents = true });
				WriteDepthAttachment(builder, frame.m_ViewerDepth, { .m_KeepsContents = true });
			},
			[&frame](const FrameGraphPassContext& context)
			{
				RecordCameraPass
				(
					frame,
					frame.m_DrawLists.m_TransmissionBatches,
					DrawPass::TRANSMISSION,
					ResolveGraphTexture(context, frame.m_SceneAtlas)
				);
			}
		);
	}

	// The transparent pass: same colour and depth attachments, loaded; it only reads the depth the opaque pass wrote
	// (the blend pipelines have depth writes off). The compiler merges it into the Viewer render pass.
	void AddTransparentPass(ViewerFrame& frame)
	{
		AddPass
		(
			frame.m_Graph,
			"Transparent",
			[&frame](FrameGraphPassBuilder& builder)
			{
				if (frame.m_HasShadow)
				{
					SampleTexture(builder, frame.m_ShadowTexture);
				}

				WriteColorAttachment(builder, frame.m_HdrColor, { .m_KeepsContents = true });
				WriteDepthAttachment(builder, frame.m_ViewerDepth, { .m_KeepsContents = true });
			},
			[&frame](const FrameGraphPassContext&)
			{
				RecordCameraPass(frame, frame.m_DrawLists.m_BlendBatches, DrawPass::BLEND);
			}
		);
	}

	// The constants of the post passes: exposure and the bloom settings (the bloom level count is what the picture can hold).
	void FillPostConstants(ViewerFrame& frame, const ViewerCamera& view)
	{
		const ModelViewer& viewer = frame.m_Viewer;
		const ViewerBloomSettings& bloom = viewer.m_Bloom;
		frame.m_BloomLevels = bloom.m_IsEnabled && bloom.m_Intensity > 0.0f
			? ViewerBloomLevelCount(viewer.m_Width, viewer.m_Height, bloom.m_LevelCount)
			: 0;
		ViewerPostConstants& postConstants = frame.m_PostConstants;
		postConstants.m_ExposureBloom[0] = view.m_Exposure;
		postConstants.m_ExposureBloom[1] = frame.m_BloomLevels != 0 ? bloom.m_Intensity : 0.0f;
		postConstants.m_ExposureBloom[2] = bloom.m_Scatter;
		postConstants.m_Threshold[0] = bloom.m_Threshold;
		postConstants.m_Threshold[1] = bloom.m_Knee;
	}

	// Fullscreen draw of one post pass: its pipeline, constants (the first texture's texel size in m_Texel) and 1 or 2 textures.
	void RecordPost(
		ViewerFrame& frame,
		GraphicsPipelineHandle pipeline,
		ViewerPostConstants constants,
		u32 firstWidth,
		u32 firstHeight,
		TextureHandle first,
		TextureHandle second
	)
	{
		constants.m_Texel[0] = 1.0f / static_cast<f32>(firstWidth);
		constants.m_Texel[1] = 1.0f / static_cast<f32>(firstHeight);
		const TextureHandle textures[2] = { first, second };
		const SamplerHandle samplers[2] =
		{
			frame.m_Viewer.m_PostSampler,
			frame.m_Viewer.m_PostSampler,
		};

		BindGraphicsPipeline(frame.m_Device, pipeline);
		PushFragmentConstants(frame.m_Device, frame.m_Cost, 0, &constants, sizeof constants);
		BindFragmentTextures
		(
			frame.m_Device,
			0,
			textures,
			samplers,
			core::IsNullHandle(second) ? 1 : 2
		);

		Draw(frame.m_Device, 3, 1, 0, 0);
		++frame.m_Cost.m_PostPasses;
	}

	// Creates the texture of a bloom level (down or up chain) and makes it the pass's colour attachment.
	void DeclareBloomLevel(ViewerFrame& frame, FrameGraphPassBuilder& builder, u32 level, bool isUp)
	{
		CORE_ASSERT(level < VIEWER_MAX_BLOOM_LEVELS);
		const ModelViewer& viewer = frame.m_Viewer;
		char* name = frame.m_BloomNames[isUp ? 1 : 0][level];
		std::snprintf
		(
			name,
			sizeof frame.m_BloomNames[0][0],
			isUp ? "ViewerBloomUp%u" : "ViewerBloomDown%u",
			level
		);

		FrameGraphTexture& texture = isUp ? frame.m_BloomUp[level] : frame.m_BloomDown[level];
		texture = CreateTransientTexture
		(
			builder,
			{ .m_DebugName = name,
			  .m_Width = BloomLevelExtent(viewer.m_Width, level),
			  .m_Height = BloomLevelExtent(viewer.m_Height, level),
			  .m_Format = VIEWER_HDR_FORMAT }
		);

		WriteColorAttachment(builder, texture, {});
	}

	// Records a bloom down level: the bright pass of the scene for level 0, else a downsample of the level before.
	void RecordBloomDown(ViewerFrame& frame, const FrameGraphPassContext& context, u32 level)
	{
		const ModelViewer& viewer = frame.m_Viewer;
		RecordPost
		(
			frame,
			level == 0 ? viewer.m_BloomBrightPipeline : viewer.m_BloomDownPipeline,
			frame.m_PostConstants,
			level == 0 ? viewer.m_Width : BloomLevelExtent(viewer.m_Width, level - 1),
			level == 0 ? viewer.m_Height : BloomLevelExtent(viewer.m_Height, level - 1),
			ResolveGraphTexture
			(
				context,
				level == 0 ? frame.m_HdrColor : frame.m_BloomDown[level - 1]
			),
			TextureHandle{}
		);
	}

	// Records a bloom up level: the coarser up level added to the down level of the same size.
	void RecordBloomUp(ViewerFrame& frame, const FrameGraphPassContext& context, u32 level)
	{
		const ModelViewer& viewer = frame.m_Viewer;
		RecordPost
		(
			frame,
			viewer.m_BloomUpPipeline,
			frame.m_PostConstants,
			BloomLevelExtent(viewer.m_Width, level + 1),
			BloomLevelExtent(viewer.m_Height, level + 1),
			ResolveGraphTexture(context, frame.m_BloomUp[level + 1]),
			ResolveGraphTexture(context, frame.m_BloomDown[level])
		);
	}

	// Bloom levels (each half the size of the one before, the first half the picture): the down chain, then the up chain.
	void AddBloomPasses(ViewerFrame& frame)
	{
		const u32 bloomLevels = frame.m_BloomLevels;
		CORE_ASSERT(bloomLevels <= VIEWER_MAX_BLOOM_LEVELS);

		for (u32 level = 0; level < bloomLevels; ++level)
		{
			AddPass
			(
				frame.m_Graph,
				level == 0 ? "BloomBright" : "BloomDown",
				[&frame, level](FrameGraphPassBuilder& builder)
				{
					SampleTexture
					(
						builder,
						level == 0 ? frame.m_HdrColor : frame.m_BloomDown[level - 1]
					);

					DeclareBloomLevel(frame, builder, level, false);
				},
				[&frame, level](const FrameGraphPassContext& context)
				{
					RecordBloomDown(frame, context, level);
				}
			);
		}

		if (bloomLevels != 0)
		{
			frame.m_BloomUp[bloomLevels - 1] = frame.m_BloomDown[bloomLevels - 1];
		}

		for (u32 step = 1; step < bloomLevels; ++step)
		{
			// from the second coarsest level up to the first
			const u32 level = bloomLevels - 1 - step;
			AddPass
			(
				frame.m_Graph,
				"BloomUp",
				[&frame, level](FrameGraphPassBuilder& builder)
				{
					SampleTexture(builder, frame.m_BloomUp[level + 1]);
					SampleTexture(builder, frame.m_BloomDown[level]);
					DeclareBloomLevel(frame, builder, level, true);
				},
				[&frame, level](const FrameGraphPassContext& context)
				{
					RecordBloomUp(frame, context, level);
				}
			);
		}
	}

	// The composite adds the bloom to the scene, applies exposure and the tone curve and writes the RGBA8 picture; with pixels
	// requested, a readback pass follows.
	void AddCompositePasses(ViewerFrame& frame, bool isReadbackWanted)
	{
		AddPass
		(
			frame.m_Graph,
			"Composite",
			[&frame](FrameGraphPassBuilder& builder)
			{
				SampleTexture(builder, frame.m_HdrColor);

				if (frame.m_BloomLevels != 0)
				{
					SampleTexture(builder, frame.m_BloomUp[0]);
				}

				WriteColorAttachment(builder, frame.m_Target, {});
			},
			[&frame](const FrameGraphPassContext& context)
			{
				const TextureHandle scene = ResolveGraphTexture(context, frame.m_HdrColor);
				RecordPost
				(
					frame,
					frame.m_Viewer.m_CompositePipeline,
					frame.m_PostConstants,
					frame.m_Viewer.m_Width,
					frame.m_Viewer.m_Height,
					scene,
					frame.m_BloomLevels != 0 ? ResolveGraphTexture(context, frame.m_BloomUp[0])
											 : scene
				);
			}
		);

		if (isReadbackWanted)
		{
			AddPass
			(
				frame.m_Graph,
				"Readback",
				[&frame](FrameGraphPassBuilder& builder)
				{
					ReadbackTexture(builder, frame.m_Target);
				},
				[](const FrameGraphPassContext&)
				{
				}
			);
		}
	}

	// Compiles and runs the frame graph, then submits the frame; fills the timings of the cost from graphStart on.
	bool FinishFrame(ViewerFrame& frame, f64 setupStart, f64 graphStart, std::vector<u8>* pixels)
	{
		Device& device = frame.m_Device;
		ViewerFrameCost& cost = frame.m_Cost;
		ModelViewer& viewer = frame.m_Viewer;
		FrameGraph& graph = frame.m_Graph;
		FrameGraphExecuteResult executed;
		const bool isGraphValid = CompileFrameGraph(graph, viewer.m_FrameGraphPool);
		const f64 recordStart = GetTimeInSeconds();
		cost.m_GraphMs = GetMilliseconds(graphStart, recordStart) - cost.m_DrawListMs;

		if (isGraphValid)
		{
			// the instance rows and indices must be on the GPU before the passes read them
			FlushUploads(device);

			// The viewer's passes have no prepare step and it holds no job system.
			executed = ExecuteFrameGraph
			(
				graph,
				viewer.m_FrameGraphPool,
				viewer.m_FrameGraphGpuPool,
				device,
				RenderContext{}
			);

			TrimGPUPool(viewer.m_FrameGraphPool, viewer.m_FrameGraphGpuPool, device);
		}
		else
		{
			CORE_LOG_ERROR
			(
				"render: viewer frame graph invalid: %s",
				DescribeFrameGraph(graph).c_str()
			);
		}

		const f64 submitStart = GetTimeInSeconds();
		cost.m_RecordMs = GetMilliseconds(recordStart, submitStart);
		const bool isSubmitted = EndFrame(device, executed.m_ReadbackTexture, pixels);
		const f64 frameEnd = GetTimeInSeconds();
		cost.m_SubmitMs = GetMilliseconds(submitStart, frameEnd);
		cost.m_TotalMs = GetMilliseconds(setupStart, frameEnd);

		return isSubmitted && executed.m_Ok;
	}
} // namespace

namespace render
{

	bool ViewerRender(ModelViewer& viewer, const ViewerCamera& view, std::vector<u8>* pixels)
	{
		PROFILE_ZONE("render::ViewerRender");
		Device& device = *viewer.m_Device;

		if (viewer.m_Draws.empty() || core::IsNullHandle(viewer.m_SpecularCube))
		{
			return false;
		}

		ViewerFrame frame(device, viewer);
		ViewerFrameCost& cost = frame.m_Cost;
		cost = {};
		const f64 setupStart = GetTimeInSeconds();
		SetUpCamera(frame, view);
		FillFrameConstants(frame, view);
		ViewerPollGraphMaterial(viewer);
		frame.m_UsesGraphMaterial =
			viewer.m_UsesGraphMaterial && IsComplete(viewer.m_GraphPipelines);

		const f64 beginFrameStart = GetTimeInSeconds();
		cost.m_SetupMs = GetMilliseconds(setupStart, beginFrameStart);

		if (!BeginFrame(device))
		{
			return false;
		}

		const f64 graphStart = GetTimeInSeconds();
		cost.m_BeginFrameMs = GetMilliseconds(beginFrameStart, graphStart);
		BeginFrameGraph(frame);
		BuildFrameDrawLists(frame, view);
		UploadFrameInstances(frame);
		FillTransmissionConstants(frame);
		AddViewerPass(frame);

		if (!frame.m_DrawLists.m_TransmissionBatches.empty())
		{
			AddTransmissionPasses(frame);
		}

		if (!frame.m_DrawLists.m_BlendBatches.empty())
		{
			AddTransparentPass(frame);
		}

		// Post-processing: bloom levels, then the composite.
		FillPostConstants(frame, view);
		AddBloomPasses(frame);
		AddCompositePasses(frame, pixels != nullptr);

		return FinishFrame(frame, setupStart, graphStart, pixels);
	}
} // namespace render
