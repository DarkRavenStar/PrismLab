// Source/Render/ModelViewer.cpp
// The PBR model viewer: uploads, camera, one frame graph pass; see ModelViewer.h.
#include "ModelViewer.h"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <utility>

#include "SDL3/SDL.h"

#include "Cull.h" // GetTimeInSeconds
#include "PackedVertex.h"
#include "SceneColorAtlas.h"
#include "ShaderBlobs.h"
#include "TextureCache.h"
#include "TextureUpload.h"

#include "Core/Hash.h"
#include "Core/Log.h"
#include "Platform/FileRead.h"
#include "Profile/Profile.h"

namespace render
{
	namespace
	{
		constexpr f32 VIEWER_CLEAR_COLOR[4] = { 0.0f, 0.0f, 0.0f, 1.0f };
		constexpr u32 BLOOM_MIN_LEVEL_EDGE = 8; // texels on the short side of the smallest bloom level
		constexpr f32 BLOOM_MAX_INTENSITY = 4.0f;
		constexpr f32 BLOOM_MAX_THRESHOLD = 64.0f;
		constexpr f32 BLOOM_MIN_KNEE = 0.01f; // the soft threshold divides by the knee
		constexpr f32 BLOOM_MAX_KNEE = 16.0f;

		// Mirror of PostConstants in Shaders/Post.hlsl: three float4 rows.
		struct ViewerPostConstants
		{
			f32 m_ExposureBloom[4]; // exposure, bloom intensity, scatter, unused
			f32 m_Threshold[4]; // bright-pass threshold, knee, unused, unused
			f32 m_Texel[4]; // 1 / width and 1 / height of the first texture the pass reads, unused, unused
		};
		static_assert(sizeof(ViewerPostConstants) == 48);

		// Edge of bloom level `level` (0 = half the picture) for a picture edge of `edge`.
		u32 BloomLevelExtent(u32 edge, u32 level)
		{
			return std::max(1u, edge >> (level + 1));
		}

		constexpr f32 FIT_MARGIN = 1.08f;  // how much room the model gets around its bounding sphere
		constexpr u32 VERTEX_UNIFORM_SLOT_VIEW = 0;
		constexpr u32 VERTEX_UNIFORM_COUNT_MODEL = 1; // view constants; the instance transforms are in the instance buffer
		constexpr u32 VERTEX_STORAGE_SLOT_INSTANCES = 0; // g_Instances of Shaders/Pbr.hlsl
		constexpr u32 VERTEX_STORAGE_COUNT_MODEL = 1;
		constexpr u32 VERTEX_SLOT_INSTANCE_INDEX = 1; // the per-instance stream of rows of the instance buffer
		constexpr u32 VERTEX_LOCATION_INSTANCE_INDEX = 5; // VertexInput.instanceIndex (TEXCOORD5) of Shaders/Pbr.hlsl
		constexpr u32 INSTANCE_INDEX_STRIDE = sizeof(u32);
		// Instance indices of one frame at most: every draw once as a shadow caster and once in the opaque or blended pass.
		constexpr u32 INSTANCE_INDICES_PER_DRAW = 2;
		constexpr u32 FRAGMENT_UNIFORM_SLOT_FRAME = 0;
		constexpr u32 FRAGMENT_UNIFORM_SLOT_MATERIAL = 1;
		constexpr u32 GRAPH_UNIFORM_SLOT_FRAME = 1;  // the generated material's parameter block owns slot 0
		constexpr u32 NO_BOUND_MATERIAL = ~0u;       // a pass that has put no material's constants and textures in place
		constexpr u32 SAMPLER_SLOT_SPECULAR = 5;
		constexpr u32 SAMPLER_SLOT_BRDF = 6;

// Layouts of the constant buffers in Pbr.hlsl.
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

		struct FrameConstantsFragment
		{
			f32 m_CameraPosition[4];
			f32 m_Sh[SH_COEFFICIENT_COUNT][4];
			f32 m_ExposureAndSpecularMip[4];
			// z = environment rotation in radians; w = backdrop peak radiance (0 = no limit)
			core::Mat4 m_ShadowViewProjection;
			f32 m_ShadowParameters
				[4];  // depth bias (clip depth), normal offset (world units), 1 / resolution, 1 = shadow map valid
			f32 m_LightInfo[4];  // light count, PCF radius
			ShaderLight m_Lights[MAX_SHADER_LIGHTS];
		};
		// The HLSL mirror is FrameConstantsFragment in Shaders/PbrLighting.hlsli (float4 / row_major float4x4 / PunctualLight, 16-byte
		// aligned members): these offsets are what DXC lays out for it.
		static_assert(offsetof(FrameConstantsFragment, m_Sh) == 16);
		static_assert(offsetof(FrameConstantsFragment, m_ExposureAndSpecularMip) == 160);
		static_assert(offsetof(FrameConstantsFragment, m_ShadowViewProjection) == 176);
		static_assert(offsetof(FrameConstantsFragment, m_ShadowParameters) == 240);
		static_assert(offsetof(FrameConstantsFragment, m_LightInfo) == 256);
		static_assert(offsetof(FrameConstantsFragment, m_Lights) == 272);
		static_assert(sizeof(FrameConstantsFragment) == 176 + 64 + 16 + 16 + MAX_SHADER_LIGHTS * 64);

		constexpr u32 SAMPLER_SLOT_FIRST_EXTENSION =
			PBR_ENVIRONMENT_FIRST_REGISTER + PBR_ENVIRONMENT_REGISTER_COUNT; // t8
		static_assert(PbrRegisterOfSlot(PBR_SLOT_SPECULAR) == SAMPLER_SLOT_FIRST_EXTENSION);
		static_assert(PbrRegisterOfSlot(PBR_SLOT_THICKNESS) + 1 == PBR_MODEL_SAMPLER_COUNT);
		constexpr u32 FRAGMENT_UNIFORM_COUNT_MODEL = 2; // frame constants, material constants
		constexpr u32 FRAGMENT_UNIFORM_SLOT_TRANSMISSION = 2; // the transmission pass's own constants
		constexpr u32 FRAGMENT_UNIFORM_COUNT_TRANSMISSION = 3;
		// Fragment samplers of the pass that blurs and packs the opaque scene: the scene, an unused second slot (Post.hlsl g_Second) and
		// the chain's levels 1 to SCENE_COLOR_MAX_LEVELS - 1.
		constexpr u32 SCENE_ATLAS_SAMPLER_COUNT = 2 + SCENE_COLOR_MAX_LEVELS - 1;
		constexpr u32 SCENE_ATLAS_FIRST_LEVEL_SLOT = 2;

		// Mirror of TransmissionConstants in Shaders/Pbr.hlsl: what the transmission pass needs to find a refracted ray's pixel.
		struct TransmissionConstants
		{
			core::Mat4 m_ViewProjection;
			f32 m_Picture[4]; // width and height of the opaque scene, number of levels of its chain, unused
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
		// per-instance stream of instance buffer rows, the attributes at the locations of VertexInput in Shaders/Pbr.hlsl.
		void FillModelVertexLayout(GraphicsPipelineDesc& desc)
		{
			desc.m_Slots[0] = { .m_Stride = sizeof(PackedVertex), .m_IsPerInstance = false };
			desc.m_Slots[VERTEX_SLOT_INSTANCE_INDEX] = { .m_Stride = INSTANCE_INDEX_STRIDE, .m_IsPerInstance = true };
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
			case SamplerWrap::MIRRORED_REPEAT:
				return SamplerAddressMode::MIRRORED_REPEAT;
			case SamplerWrap::CLAMP_TO_EDGE:
				return SamplerAddressMode::CLAMP_TO_EDGE;
			default:
				return SamplerAddressMode::REPEAT;
			}
		}

		SamplerFilterMode ToDevice(SamplerFilter filter)
		{
			return filter == SamplerFilter::NEAREST ? SamplerFilterMode::NEAREST : SamplerFilterMode::LINEAR;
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
			const char* shaderFile = "Pbr"
		)
		{
			std::vector<u8> spirv;
			std::vector<u8> dxil;
			if (!ReadShaderBlobForBackend(directory, shaderFile, entry, UsesSpirvShaders(device), spirv, dxil))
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

		// Inverse of a general 4x4 matrix (row-major) by cofactors; the identity when singular.
		core::Mat4 Invert(const core::Mat4& m)
		{
			const f32* a = m.m_Values;
			f32 inverse[16];
			inverse[0] = a[5] * a[10] * a[15] - a[5] * a[11] * a[14] - a[9] * a[6] * a[15] + a[9] * a[7] * a[14] +
				a[13] * a[6] * a[11] - a[13] * a[7] * a[10];
			inverse[4] = -a[4] * a[10] * a[15] + a[4] * a[11] * a[14] + a[8] * a[6] * a[15] - a[8] * a[7] * a[14] -
				a[12] * a[6] * a[11] + a[12] * a[7] * a[10];
			inverse[8] = a[4] * a[9] * a[15] - a[4] * a[11] * a[13] - a[8] * a[5] * a[15] + a[8] * a[7] * a[13] +
				a[12] * a[5] * a[11] - a[12] * a[7] * a[9];
			inverse[12] = -a[4] * a[9] * a[14] + a[4] * a[10] * a[13] + a[8] * a[5] * a[14] - a[8] * a[6] * a[13] -
				a[12] * a[5] * a[10] + a[12] * a[6] * a[9];
			inverse[1] = -a[1] * a[10] * a[15] + a[1] * a[11] * a[14] + a[9] * a[2] * a[15] - a[9] * a[3] * a[14] -
				a[13] * a[2] * a[11] + a[13] * a[3] * a[10];
			inverse[5] = a[0] * a[10] * a[15] - a[0] * a[11] * a[14] - a[8] * a[2] * a[15] + a[8] * a[3] * a[14] +
				a[12] * a[2] * a[11] - a[12] * a[3] * a[10];
			inverse[9] = -a[0] * a[9] * a[15] + a[0] * a[11] * a[13] + a[8] * a[1] * a[15] - a[8] * a[3] * a[13] -
				a[12] * a[1] * a[11] + a[12] * a[3] * a[9];
			inverse[13] = a[0] * a[9] * a[14] - a[0] * a[10] * a[13] - a[8] * a[1] * a[14] + a[8] * a[2] * a[13] +
				a[12] * a[1] * a[10] - a[12] * a[2] * a[9];
			inverse[2] = a[1] * a[6] * a[15] - a[1] * a[7] * a[14] - a[5] * a[2] * a[15] + a[5] * a[3] * a[14] +
				a[13] * a[2] * a[7] - a[13] * a[3] * a[6];
			inverse[6] = -a[0] * a[6] * a[15] + a[0] * a[7] * a[14] + a[4] * a[2] * a[15] - a[4] * a[3] * a[14] -
				a[12] * a[2] * a[7] + a[12] * a[3] * a[6];
			inverse[10] = a[0] * a[5] * a[15] - a[0] * a[7] * a[13] - a[4] * a[1] * a[15] + a[4] * a[3] * a[13] +
				a[12] * a[1] * a[7] - a[12] * a[3] * a[5];
			inverse[14] = -a[0] * a[5] * a[14] + a[0] * a[6] * a[13] + a[4] * a[1] * a[14] - a[4] * a[2] * a[13] -
				a[12] * a[1] * a[6] + a[12] * a[2] * a[5];
			inverse[3] = -a[1] * a[6] * a[11] + a[1] * a[7] * a[10] + a[5] * a[2] * a[11] - a[5] * a[3] * a[10] -
				a[9] * a[2] * a[7] + a[9] * a[3] * a[6];
			inverse[7] = a[0] * a[6] * a[11] - a[0] * a[7] * a[10] - a[4] * a[2] * a[11] + a[4] * a[3] * a[10] +
				a[8] * a[2] * a[7] - a[8] * a[3] * a[6];
			inverse[11] = -a[0] * a[5] * a[11] + a[0] * a[7] * a[9] + a[4] * a[1] * a[11] - a[4] * a[3] * a[9] -
				a[8] * a[1] * a[7] + a[8] * a[3] * a[5];
			inverse[15] = a[0] * a[5] * a[10] - a[0] * a[6] * a[9] - a[4] * a[1] * a[10] + a[4] * a[2] * a[9] +
				a[8] * a[1] * a[6] - a[8] * a[2] * a[5];
			const f32 determinant = a[0] * inverse[0] + a[1] * inverse[4] + a[2] * inverse[8] + a[3] * inverse[12];
			core::Mat4 out;
			if (std::fabs(determinant) < 1e-20f)
			{
				return out;
			}
			for (u32 i = 0; i < 16; ++i)
			{
				out.m_Values[i] = inverse[i] / determinant;
			}
			return out;
		}

		// Rows of the inverse transpose of the linear part of `world`, up to a positive factor which the shader removes by
		// normalising: the cofactor matrix, negated for a mirroring transform (the cofactors carry the determinant's sign,
		// and normals would point into the surface). The fourth column is 0.
		void ComputeNormalRows(const core::Affine& world, f32 (&rows)[12])
		{
			const core::Vec3 r0 = { world.m_Values[0], world.m_Values[1], world.m_Values[2] };
			const core::Vec3 r1 = { world.m_Values[4], world.m_Values[5], world.m_Values[6] };
			const core::Vec3 r2 = { world.m_Values[8], world.m_Values[9], world.m_Values[10] };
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
				const u32 count = static_cast<u32>(std::min<size_t>(INSTANCE_UPLOAD_CHUNK_ROWS, draws.size() - first));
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
					std::memcpy(rows[i].m_WorldRows, draw.m_WorldFromLocal.m_Values, sizeof rows[i].m_WorldRows);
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
			return viewer.m_IsTextureCompressionEnabled ? QueryTextureCodecSupport(viewer.m_Device->m_Capabilities)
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
			const bool isReady =
				ready != nullptr && (!ready->m_Compressed.m_Levels.empty() || !ready->m_MipChain.m_Levels.empty());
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
				return CreateTextureFromCompressed(*viewer.m_Device, prepared.m_Compressed, "ModelImage");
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
					CORE_LOG_ERROR("render: upload of level %u (%ux%u) of a model image failed", level, width, height);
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
			std::vector<ViewerLodRange> m_LodRanges;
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
		viewer.m_ModelVertexShader =
			LoadShader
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
		viewer.m_ShadowVertexShader =
			LoadShader
			(
				device,
				shaderDirectory,
				"VSShadow",
				ShaderStage::VERTEX,
				VERTEX_UNIFORM_COUNT_MODEL,
				0,
				VERTEX_STORAGE_COUNT_MODEL
			);
		viewer.m_ShadowFragmentShader = LoadShader(device, shaderDirectory, "PSShadow", ShaderStage::FRAGMENT, 0, 0);
		viewer.m_ShadowMaskVertexShader =
			LoadShader
			(
				device,
				shaderDirectory,
				"VSShadowMask",
				ShaderStage::VERTEX,
				VERTEX_UNIFORM_COUNT_MODEL,
				0,
				VERTEX_STORAGE_COUNT_MODEL
			);
		viewer.m_ShadowMaskFragmentShader =
			LoadShader(device, shaderDirectory, "PSShadowMask", ShaderStage::FRAGMENT, FRAGMENT_UNIFORM_COUNT_MODEL, 1);
		viewer.m_BackgroundVertex = LoadShader(device, shaderDirectory, "VSBackground", ShaderStage::VERTEX, 1, 0);
		viewer.m_BackgroundFragment =
			LoadShader(device, shaderDirectory, "PSBackground", ShaderStage::FRAGMENT, 1, VIEWER_TEXTURE_SLOT_COUNT);
		viewer.m_ColorTarget = CreateViewerColorTarget(device, width, height);
		viewer.m_PostVertexShader = LoadShader(device, shaderDirectory, "VSPost", ShaderStage::VERTEX, 0, 0, 0, "Post");
		viewer.m_BloomBrightFragment =
			LoadShader(device, shaderDirectory, "PSBloomBright", ShaderStage::FRAGMENT, 1, 1, 0, "Post");
		viewer.m_BloomDownFragment =
			LoadShader(device, shaderDirectory, "PSBloomDown", ShaderStage::FRAGMENT, 1, 1, 0, "Post");
		viewer.m_BloomUpFragment =
			LoadShader(device, shaderDirectory, "PSBloomUp", ShaderStage::FRAGMENT, 1, 2, 0, "Post");
		viewer.m_CompositeFragment =
			LoadShader(device, shaderDirectory, "PSComposite", ShaderStage::FRAGMENT, 1, 2, 0, "Post");
		viewer.m_SceneDownFragment =
			LoadShader(device, shaderDirectory, "PSSceneDown", ShaderStage::FRAGMENT, 1, 1, 0, "Post");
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
		postPipeline.m_DepthFormat = TextureFormat::NONE; // the post passes have no depth attachment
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
		GraphicsPipelineDesc modelPipeline;
		modelPipeline.m_DebugName = "pbr model";
		modelPipeline.m_ColorFormat = VIEWER_HDR_FORMAT; // linear light; Post.hlsl makes the picture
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
		// The pixels of the default textures are uploaded by ViewerSetModel.
		const bool ok = !core::IsNullHandle(viewer.m_ModelVertexShader) &&
			!core::IsNullHandle(viewer.m_ModelFragment) && !core::IsNullHandle(viewer.m_BackgroundVertex) &&
			!core::IsNullHandle(viewer.m_BackgroundFragment) && !core::IsNullHandle(viewer.m_ModelPipeline) &&
			!core::IsNullHandle(viewer.m_ModelPipelineDoubleSided) &&
			!core::IsNullHandle(viewer.m_BackgroundPipeline) && !core::IsNullHandle(viewer.m_ColorTarget) &&
			!core::IsNullHandle(viewer.m_ShadowPipeline) && !core::IsNullHandle(viewer.m_ShadowMap) &&
			!core::IsNullHandle(viewer.m_ShadowSampler) &&
			!core::IsNullHandle(viewer.m_ShadowMaskPipeline) && !core::IsNullHandle(viewer.m_BlendPipeline) &&
			!core::IsNullHandle(viewer.m_BlendPipelineDoubleSided) &&
			!core::IsNullHandle(viewer.m_ModelPipelineMirrored) &&
			!core::IsNullHandle(viewer.m_BlendPipelineMirrored) && !core::IsNullHandle(viewer.m_DefaultWhite) &&
			!core::IsNullHandle(viewer.m_DefaultNormal) && !core::IsNullHandle(viewer.m_BloomBrightPipeline) &&
			!core::IsNullHandle(viewer.m_BloomDownPipeline) && !core::IsNullHandle(viewer.m_BloomUpPipeline) &&
			!core::IsNullHandle(viewer.m_CompositePipeline) && !core::IsNullHandle(viewer.m_PostSampler) &&
			!core::IsNullHandle(viewer.m_TransmissionPipeline) &&
			!core::IsNullHandle(viewer.m_TransmissionPipelineDoubleSided) &&
			!core::IsNullHandle(viewer.m_TransmissionPipelineMirrored) &&
			!core::IsNullHandle(viewer.m_SceneDownPipeline) && !core::IsNullHandle(viewer.m_SceneAtlasPipeline);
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
			DestroyGraphicsPipeline(device, viewer.m_GraphPipelineMirrored); // before the set's fragment shader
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
			DestroyGpuPool(viewer.m_FrameGraphGpuPool, device);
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
		viewer.m_GrownBoundingSphere = GrowViewerBoundingSphere(viewer.m_BoundingSphere, viewer.m_Draws);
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
			for (const MeshLod& lod : source.m_Lods)
			{
				viewer.m_LodRanges.push_back({ .m_FirstIndex = lodBase + lod.m_FirstIndex,
											   .m_IndexCount = lod.m_IndexCount,
											   .m_Error = lod.m_Error });
				viewer.m_LodErrors.push_back(lod.m_Error);
			}
		}
		viewer.m_IndexType = ChooseIndexType(largestVertexCount);
		// A buffer size is a u32: a model past 4 GiB of vertices or indices is refused, not truncated.
		const u64 vertexBytes = static_cast<u64>(packedVertices.m_Count) * sizeof(PackedVertex);
		const u64 instanceBytes = static_cast<u64>(model.m_Instances.size()) * sizeof(DrawConstantsVertex);
		const u64 instanceIndexBytes =
			static_cast<u64>(model.m_Instances.size()) * INSTANCE_INDICES_PER_DRAW * INSTANCE_INDEX_STRIDE;
		const u64 indexBytesTotal = static_cast<u64>(indices.size()) * IndexBytes(viewer.m_IndexType);
		const u64 largestBufferBytes = std::max({ vertexBytes, indexBytesTotal, instanceBytes, instanceIndexBytes });
		if (largestBufferBytes > UINT32_MAX)
		{
			CORE_LOG_ERROR
			(
				"render: the model needs a %llu-byte buffer, more than a buffer can hold",
				static_cast<unsigned long long>(largestBufferBytes)
			);
			return fail();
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
			  .m_Size = static_cast<u32>(indices.size() * IndexBytes(viewer.m_IndexType)),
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
		if (core::IsNullHandle(viewer.m_Vertices) || core::IsNullHandle(viewer.m_Indices) ||
			core::IsNullHandle(viewer.m_InstanceBuffer) || core::IsNullHandle(viewer.m_InstanceIndexBuffer))
		{
			return fail();
		}

		const std::vector<TextureRole> imageRoles = ClassifyModelImages(model);
		if (!BeginFrame(device))
		{
			return fail();
		}

		bool isUploaded =
			UploadToBuffer(device, viewer.m_Vertices, 0, packedVertices.m_Items, static_cast<u32>(vertexBytes));
		const std::vector<u8> indexBytes = PackIndices(indices, viewer.m_IndexType);
		isUploaded =
			UploadToBuffer(device, viewer.m_Indices, 0, indexBytes.data(), static_cast<u32>(indexBytes.size())) &&
			isUploaded;
		// The default textures are uploaded again here (cheap) so they are on the GPU before the first draw.
		const u8 white[4] = { 255, 255, 255, 255 };
		const u8 flat[4] = { 128, 128, 255, 255 };
		isUploaded = UploadToTexture(device, viewer.m_DefaultWhite, white, 1, 1) && isUploaded;
		isUploaded = UploadToTexture(device, viewer.m_DefaultNormal, flat, 1, 1) && isUploaded;
		std::vector<TextureHandle> imageTextures(model.m_Images.size());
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
		// Samplers: one per glTF sampler of the file, then the default (repeat, linear, mips) for textures without one.
		for (const ModelSampler& source : model.m_Samplers)
		{
			viewer.m_Samplers.push_back(CreateViewerSampler(device, source));
		}
		const u32 defaultSampler = static_cast<u32>(viewer.m_Samplers.size());
		viewer.m_Samplers.push_back(CreateViewerSampler(device, ModelSampler{}));
		// Textures that a slot does not fill read a neutral texture: flat for normal maps, white for everything else.
		const auto fillTextures = [&](ViewerMaterial& target, const ModelMaterial& source)
		{
			for (u32 slot = 0; slot < PBR_TEXTURE_SLOT_COUNT; ++slot)
			{
				const ModelTextureSlot& texture = PbrSlotOf(source, slot);
				const bool isNormal = slot == PBR_SLOT_NORMAL || slot == PBR_SLOT_CLEARCOAT_NORMAL;
				const bool hasImage = texture.m_Image != NO_INDEX && texture.m_Image < imageTextures.size() &&
					!core::IsNullHandle(imageTextures[texture.m_Image]);
				target.m_Textures[slot] = hasImage ? imageTextures[texture.m_Image]
												   : (isNormal ? viewer.m_DefaultNormal : viewer.m_DefaultWhite);
				target.m_Samplers[slot] =
					texture.m_Sampler < model.m_Samplers.size() ? texture.m_Sampler : defaultSampler;
			}
		};
		viewer.m_Materials.reserve(model.m_Materials.size() + 1);
		for (const ModelMaterial& source : model.m_Materials)
		{
			ViewerMaterial material;
			material.m_Constants = PackPbrMaterial(source);
			fillTextures(material, source);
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
		fallback.m_Constants = PackPbrMaterial(neutral);
		fillTextures(fallback, neutral);
		const u32 fallbackIndex = static_cast<u32>(viewer.m_Materials.size());
		viewer.m_Materials.push_back(fallback);
		for (const ModelInstance& instance : model.m_Instances)
		{
			ViewerDraw draw = primitiveSlices[instance.m_Primitive];
			const u32 materialIndex = instance.m_Material != NO_INDEX
				? instance.m_Material
				: model.m_Primitives[instance.m_Primitive].m_Material;
			draw.m_Material =
				materialIndex != NO_INDEX && materialIndex < fallbackIndex ? materialIndex : fallbackIndex;
			draw.m_WorldFromLocal = instance.m_WorldFromLocal;
			draw.m_WorldScale = core::MaxAxisScale(instance.m_WorldFromLocal);
			draw.m_LocalCenter = model.m_Primitives[instance.m_Primitive].m_Mesh.m_BoundingSphere.m_Center;
			draw.m_LocalRadius = model.m_Primitives[instance.m_Primitive].m_Mesh.m_BoundingSphere.m_Radius;
			draw.m_WorldCenter = core::TransformPoint(instance.m_WorldFromLocal, draw.m_LocalCenter);
			ComputeNormalRows(instance.m_WorldFromLocal, draw.m_NormalRows);
			viewer.m_Draws.push_back(draw);
		}
		isUploaded = UploadInstanceRows(device, viewer.m_InstanceBuffer, viewer.m_Draws) && isUploaded;
		viewer.m_IsInstanceBufferDirty = false;
		const bool isSubmitted = EndFrame(device, {}, nullptr);
		if (!isUploaded || !isSubmitted)
		{
			CORE_LOG_ERROR("render: the model's data did not reach the GPU");
			return fail();
		}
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
		viewer.m_BoundingSphere = model.m_BoundingSphere;
		viewer.m_GrownBoundingSphere = viewer.m_BoundingSphere;
		++viewer.m_ContentRevision;
		DestroyModel(viewer, oldModel);

		return true;
	}

	bool ViewerSetEnvironment(ModelViewer& viewer, const BakedIbl& ibl)
	{
		PROFILE_ZONE("render::ViewerSetEnvironment");
		Device& device = *viewer.m_Device;
		++viewer.m_ContentRevision;
		DestroyTexture(device, viewer.m_SpecularCube);
		DestroyTexture(device, viewer.m_BackgroundCube);
		DestroyTexture(device, viewer.m_BrdfLut);
		viewer.m_BackgroundCube = {};
		viewer.m_SpecularCube = CreateTexture
		(
			device,
			{ .m_DebugName = "EnvironmentSpecular",
			  .m_Width = ibl.m_SpecularSize,
			  .m_Height = ibl.m_SpecularSize,
			  .m_Format = TextureFormat::RG11B10F,
			  .m_Type = TextureType::TEXTURE_CUBE,
			  .m_MipLevels = ibl.m_SpecularMipCount,
			  .m_IsSampledOnly = true }
		);
		viewer.m_BrdfLut = CreateTexture
		(
			device,
			{ .m_DebugName = "BrdfTable",
			  .m_Width = ibl.m_LutSize,
			  .m_Height = ibl.m_LutSize,
			  .m_Format = TextureFormat::RG16F,
			  .m_IsSampledOnly = true }
		);
		if (core::IsNullHandle(viewer.m_SpecularCube) || core::IsNullHandle(viewer.m_BrdfLut) || !BeginFrame(device))
		{
			ReleaseEnvironment(viewer);
			return false;
		}

		bool isUploaded = true;
		if (ibl.m_BackgroundSize != 0 && ibl.m_Background.size() >= static_cast<size_t>(CUBE_FACE_COUNT) * ibl.m_BackgroundSize * ibl.m_BackgroundSize * 4)
		{
			// Half floats, not RG11B10F: a backdrop is seen close up, and the packed format's 5 to 6 mantissa bits show as bands
			// in a smooth sky.
			viewer.m_BackgroundCube = CreateTexture
			(
				device,
				{ .m_DebugName = "EnvironmentBackground",
				  .m_Width = ibl.m_BackgroundSize,
				  .m_Height = ibl.m_BackgroundSize,
				  .m_Format = TextureFormat::RGBA16F,
				  .m_Type = TextureType::TEXTURE_CUBE,
				  .m_MipLevels = 1,
				  .m_IsSampledOnly = true }
			);
			const size_t backgroundFaceTexels = static_cast<size_t>(ibl.m_BackgroundSize) * ibl.m_BackgroundSize;
			std::vector<u16> backgroundHalf(backgroundFaceTexels * 4);
			for (u32 face = 0; face < CUBE_FACE_COUNT && !core::IsNullHandle(viewer.m_BackgroundCube); ++face)
			{
				const f32* source = ibl.m_Background.data() + backgroundFaceTexels * 4 * face;
				for (size_t i = 0; i < backgroundHalf.size(); ++i)
				{
					backgroundHalf[i] = FloatToHalf(source[i]);
				}
				isUploaded = UploadToTextureLevel
				(
					device,
					viewer.m_BackgroundCube,
					backgroundHalf.data(),
					static_cast<u32>(backgroundHalf.size() * sizeof(u16)),
					ibl.m_BackgroundSize,
					ibl.m_BackgroundSize,
					0,
					face
				) && isUploaded;
			}
			isUploaded = !core::IsNullHandle(viewer.m_BackgroundCube) && isUploaded;
		}
		std::vector<u32> packed; // one RG11B10F word per texel of a face; the source's fourth float is not stored
		for (u32 mip = 0; mip < ibl.m_SpecularMipCount; ++mip)
		{
			const u32 size = SpecularMipSize(ibl, mip);
			const size_t faceTexels = static_cast<size_t>(size) * size;
			packed.resize(faceTexels);
			for (u32 face = 0; face < CUBE_FACE_COUNT; ++face)
			{
				const f32* source =
					ibl.m_PrefilteredSpecular.data() + SpecularMipOffset(ibl, mip) + faceTexels * 4 * face;
				for (size_t i = 0; i < faceTexels; ++i)
				{
					packed[i] = PackRg11B10(source[i * 4 + 0], source[i * 4 + 1], source[i * 4 + 2]);
				}
				isUploaded = UploadToTextureLevel
				(
					device,
					viewer.m_SpecularCube,
					packed.data(),
					static_cast<u32>(packed.size() * sizeof(u32)),
					size,
					size,
					mip,
					face
				) && isUploaded;
			}
		}
		std::vector<u16> half(ibl.m_BrdfLut.size()); // scale and bias of each texel, the table's own layout
		for (size_t i = 0; i < half.size(); ++i)
		{
			half[i] = FloatToHalf(ibl.m_BrdfLut[i]);
		}
		isUploaded = UploadToTextureLevel
		(
			device,
			viewer.m_BrdfLut,
			half.data(),
			static_cast<u32>(half.size() * sizeof(u16)),
			ibl.m_LutSize,
			ibl.m_LutSize,
			0,
			0
		) && isUploaded;
		const bool isSubmitted = EndFrame(device, {}, nullptr);
		if (!isUploaded || !isSubmitted)
		{
			CORE_LOG_ERROR("render: the environment's textures did not reach the GPU");
			ReleaseEnvironment(viewer);
			return false;
		}

		std::memcpy(viewer.m_ShIrradiance, ibl.m_ShIrradiance, sizeof viewer.m_ShIrradiance);
		viewer.m_SpecularMipCount = ibl.m_SpecularMipCount;
		return true;
	}

	namespace
	{
		// Appended to the generated material HLSL. Uses MaterialInputs / MaterialSurface / EvaluateMaterial from it and ShadePbr from
		// PbrLighting.hlsli; the varyings match VSModel of Pbr.hlsl, which is the vertex shader of the graph pipeline too.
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
		void PushVertexConstants(Device& device, ViewerFrameCost& cost, u32 slot, const void* data, u32 size)
		{
			PushVertexUniforms(device, slot, data, size);
			++cost.m_UniformPushes;
			cost.m_VertexUniformBytes += size;
		}

		void PushFragmentConstants(Device& device, ViewerFrameCost& cost, u32 slot, const void* data, u32 size)
		{
			PushFragmentUniforms(device, slot, data, size);
			++cost.m_UniformPushes;
			cost.m_FragmentUniformBytes += size;
		}

		// Level of detail: the coarsest simplified level whose error stays under LOD_MAX_ERROR_PIXELS at the draw's distance, or
		// the full mesh.
		ViewerIndexRange ChooseDrawRange
		(
			const ModelViewer& viewer,
			const ViewerDraw& draw,
			core::Vec3 eye,
			f32 lodPixelsPerWorldUnit
		)
		{
			if (viewer.m_UsesLods && draw.m_LodCount > 0)
			{
				const u32 level = SelectLodByErrors
				(
					viewer.m_LodErrors.data() + draw.m_FirstLod,
					draw.m_LodCount,
					draw.m_WorldScale,
					Length(draw.m_WorldCenter - eye),
					lodPixelsPerWorldUnit
				);
				if (level > 0)
				{
					const ViewerLodRange& range = viewer.m_LodRanges[draw.m_FirstLod + level - 1];
					return { range.m_FirstIndex, range.m_IndexCount };
				}
			}
			return { draw.m_FirstIndex, draw.m_IndexCount };
		}

		// The model's two vertex streams: the vertices, and the instance buffer row of every instance of the frame's batches.
		void BindModelVertexStreams(Device& device, const ModelViewer& viewer)
		{
			const BufferHandle streams[] = { viewer.m_Vertices, viewer.m_InstanceIndexBuffer };
			BindVertexBuffers(device, 0, streams, 2);
		}

		bool ReadTextFile(const std::string& path, std::string& out)
		{
			return platform::ReadWholeFile(path.c_str(), out) == platform::PlatformStatus::OK;
		}
	} // namespace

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
		if (!ReadTextFile(viewer.m_ShaderDirectory + "/PbrLighting.hlsli", lighting))
		{
			SetMaterialCompileFailure(viewer.m_GraphCompile, "PbrLighting.hlsli not found in the shader directory");
			return;
		}
		// The frame constants of the viewer take fragment slot 1 here: slot 0 belongs to the generated MaterialParams block.
		const std::string text = "#define PRISMLAB_PBR_FRAME_REGISTER b1\n#define PRISMLAB_PBR_FRAME_BINDING 1\n" +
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

	bool ViewerSetGraphTexture(ModelViewer& viewer, u32 slot, const u8* rgba, u32 width, u32 height)
	{
		if (viewer.m_Device == nullptr || rgba == nullptr || width == 0 || height == 0 ||
			slot >= MATERIAL_TEXTURE_SLOT_COUNT)
		{
			return false;
		}
		Device& device = *viewer.m_Device;
		++viewer.m_ContentRevision;
		DestroyTexture(device, viewer.m_GraphTextures[slot]);
		viewer.m_GraphTextures[slot] = CreateTexture
		(
			device,
			{
				.m_DebugName = "GraphTexture",
				.m_Width = width,
				.m_Height = height,
				.m_Format = TextureFormat::RGBA8,
			}
		);
		if (core::IsNullHandle(viewer.m_GraphTextures[slot]) || !BeginFrame(device))
		{
			return false;
		}
		const bool isUploaded = UploadToTexture(device, viewer.m_GraphTextures[slot], rgba, width, height);
		const bool isEnded = EndFrame(device, {}, nullptr);
		return isUploaded && isEnded;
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
			return viewer.m_GraphCompile.m_State; // changed since the poll: the next one starts over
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
		const bool isSwapped = SwapGraphMaterialPipelines(viewer.m_GraphPipelines, candidate, retired);
		if (isSwapped)
		{
			std::swap(viewer.m_GraphPipelineMirrored, mirrored);
		}

		DestroyGraphicsPipeline(device, mirrored); // the replaced one, or the candidate's
		DestroyGraphMaterialPipelines(device, retired); // the replaced set, or the candidate's partial objects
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
		const bool usesGraphMaterial = viewer.m_UsesGraphMaterial && IsComplete(viewer.m_GraphPipelines);
		const u64 numbers[] =
		{
			viewer.m_Width,
			viewer.m_Height,
			viewer.m_ContentRevision,
			viewer.m_Draws.size(),
			viewer.m_UsesLods,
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
		hash = core::HashBytes64(graphParameters.data(), graphParameters.size() * sizeof(f32), hash);

		// The rows are rows of floats without padding, and PackLights zeroes the unused ones.
		ShaderLights lights;
		PackLights(viewer.m_Lights, lights);
		const u64 lightCount[] = { lights.m_Count };
		hash = core::HashBytes64(lightCount, sizeof lightCount, hash);
		return core::HashBytes64(lights.m_Lights, sizeof lights.m_Lights, hash);
	}

	bool ViewerRender(ModelViewer& viewer, const ViewerCamera& view, std::vector<u8>* pixels)
	{
		PROFILE_ZONE("render::ViewerRender");
		Device& device = *viewer.m_Device;
		if (viewer.m_Draws.empty() || core::IsNullHandle(viewer.m_SpecularCube))
		{
			return false;
		}
		ViewerFrameCost& cost = viewer.m_FrameCost;
		cost = {};
		const f64 setupStart = GetTimeInSeconds();
		// Orbit camera: looks at the centre of the model's bounding sphere from a distance that fits it.
		const f32 radius = std::fmax(viewer.m_BoundingSphere.m_Radius, 1e-3f);
		const f32 grownExtent = core::Length(viewer.m_GrownBoundingSphere.m_Center - viewer.m_BoundingSphere.m_Center) +
			viewer.m_GrownBoundingSphere.m_Radius;
		const f32 distance = radius / std::sin(view.m_FieldOfView * 0.5f) * FIT_MARGIN * view.m_DistanceScale;
		const core::Vec3 orbitCenter = viewer.m_BoundingSphere.m_Center;
		const core::Vec3 eye = orbitCenter +
			core::Vec3{ std::cos(view.m_Pitch) * std::sin(view.m_Yaw),
						std::sin(view.m_Pitch),
						std::cos(view.m_Pitch) * std::cos(view.m_Yaw) } *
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
			LookAt(eye, orbitCenter, { 0.0f, 1.0f, 0.0f })
		);
		ViewConstantsVertex viewConstants = {};
		viewConstants.m_ViewProjection = viewProjection;
		viewConstants.m_InverseViewProjection = Invert(viewProjection);
		FrameConstantsFragment frameConstants = {};
		frameConstants.m_CameraPosition[0] = eye.x;
		frameConstants.m_CameraPosition[1] = eye.y;
		frameConstants.m_CameraPosition[2] = eye.z;
		std::memcpy(frameConstants.m_Sh, viewer.m_ShIrradiance, sizeof frameConstants.m_Sh);
		frameConstants.m_ExposureAndSpecularMip[0] = view.m_Exposure;
		frameConstants.m_ExposureAndSpecularMip[1] = static_cast<f32>(viewer.m_SpecularMipCount - 1);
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
		const bool hasShadow = shadowFit.m_Resolution != 0;
		if (hasShadow)
		{
			frameConstants.m_ShadowViewProjection = shadowFit.m_ViewProjection;
			frameConstants.m_ShadowParameters[0] = ShadowDepthBias(viewer.m_Shadow.m_DepthBiasTexels, shadowFit);
			frameConstants.m_ShadowParameters[1] = viewer.m_Shadow.m_NormalBiasTexels * shadowFit.m_WorldUnitsPerTexel;
			frameConstants.m_ShadowParameters[2] = 1.0f / static_cast<f32>(shadowFit.m_Resolution);
			frameConstants.m_ShadowParameters[3] = 1.0f;
		}

		ViewerPollGraphMaterial(viewer);
		const bool usesGraphMaterial = viewer.m_UsesGraphMaterial && IsComplete(viewer.m_GraphPipelines);
		const f64 beginFrameStart = GetTimeInSeconds();
		cost.m_SetupMs = GetMilliseconds(setupStart, beginFrameStart);
		if (!BeginFrame(device))
		{
			return false;
		}
		const f64 graphStart = GetTimeInSeconds();
		cost.m_BeginFrameMs = GetMilliseconds(beginFrameStart, graphStart);
		FrameGraph& graph = viewer.m_FrameGraph;
		ResetFrameGraph(graph);
		const FrameGraphTexture target = ImportTexture
		(
			graph,
			{ .m_DebugName = "ViewerColor",
			  .m_Width = viewer.m_Width,
			  .m_Height = viewer.m_Height,
			  .m_Format = TextureFormat::RGBA8 },
			false,
			PackTextureHandle(viewer.m_ColorTarget)
		);
		MarkOutput(graph, target);
		FrameGraphTexture hdrColor; // created by the Viewer pass: the forward passes' linear light, input of the post passes
		FrameGraphTexture shadowTexture;
		if (hasShadow)
		{
			shadowTexture = ImportTexture
			(
				graph,
				{ .m_DebugName = "ViewerShadowMap",
				  .m_Width = shadowFit.m_Resolution,
				  .m_Height = shadowFit.m_Resolution,
				  .m_Format = TextureFormat::D16 },
				false,
				PackTextureHandle(viewer.m_ShadowMap)
			);
			AddPass
			(
				graph,
				"Shadow",
				[&](FrameGraphPassBuilder& builder)
				{
					FrameGraphAttachmentDesc depthDecl = { .m_HasClear = true };
					depthDecl.m_ClearValue.m_Value[0] = 1.0f;
					WriteDepthAttachment(builder, shadowTexture, depthDecl);
				},
				[&](const FrameGraphPassContext&)
				{
					BindIndexBuffer(device, viewer.m_Indices, viewer.m_IndexType);
					BindModelVertexStreams(device, viewer);
					ViewConstantsVertex shadowView = {};
					shadowView.m_ViewProjection = shadowFit.m_ViewProjection; // the light is the camera of this pass
					bool isMaskPipelineBound = false;
					bool isAnyPipelineBound = false;
					u32 boundMaterial = NO_BOUND_MATERIAL; // of the masked batches
					// Unmasked batches first, then the masked ones grouped by material (BuildViewerDrawBatchesSystem).
					for (const ViewerDrawBatch& batch : viewer.m_DrawLists.m_ShadowBatches)
					{
						const bool isMasked = batch.m_IsMasked;
						if (!isAnyPipelineBound || isMasked != isMaskPipelineBound)
						{
							BindGraphicsPipeline
							(
								device,
								isMasked ? viewer.m_ShadowMaskPipeline : viewer.m_ShadowPipeline
							);
							if (!isAnyPipelineBound)
							{
								// Once for the pass: a push or binding lasts until the pass ends (Device.h), also across
								// pipelines.
								PushVertexConstants
								(
									device,
									cost,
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
							isMaskPipelineBound = isMasked;
							isAnyPipelineBound = true;
							if (isMasked)
							{
								// The mask shader reads nothing from slot 0, below its material's slot; the frame data fills
								// it, once for every bind of the pipeline.
								PushFragmentConstants
								(
									device,
									cost,
									FRAGMENT_UNIFORM_SLOT_FRAME,
									&frameConstants,
									sizeof frameConstants
								);
							}
						}
						if (isMasked && batch.m_Material != boundMaterial)
						{
							// The alpha test reads the material's base colour texture, alpha factor and cutoff.
							boundMaterial = batch.m_Material;
							const ViewerMaterial& material = viewer.m_Materials[batch.m_Material];
							PushFragmentConstants
							(
								device,
								cost,
								FRAGMENT_UNIFORM_SLOT_MATERIAL,
								&material.m_Constants,
								sizeof material.m_Constants
							);
							const TextureHandle base = material.m_Textures[PBR_SLOT_BASE_COLOR];
							const SamplerHandle sampler = viewer.m_Samplers[material.m_Samplers[PBR_SLOT_BASE_COLOR]];
							BindFragmentTextures(device, 0, &base, &sampler, 1);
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
						++cost.m_DrawCalls;
					}
				}
			);
		}

		// Pixels one world unit covers at distance 1, for the level of detail choice.
		const f32 lodPixelsPerWorldUnit =
			static_cast<f32>(viewer.m_Height) / (2.0f * std::tan(view.m_FieldOfView * 0.5f));

		const f64 drawListStart = GetTimeInSeconds();
		const core::Frustum cameraFrustum = core::ExtractFrustum(viewProjection);
		ViewerDrawLists& drawLists = viewer.m_DrawLists;
		BuildViewerDrawListsSystem
		(
			drawLists,
			viewer.m_Draws,
			viewer.m_Materials,
			usesGraphMaterial,
			eye,
			&cameraFrustum
		);
		// The level of detail of every listed draw, then the instanced batches of the three passes.
		drawLists.m_DrawRanges.resize(viewer.m_Draws.size());
		for (const std::vector<u32>* order :
			 { &drawLists.m_OpaqueDraws, &drawLists.m_TransmissionDraws, &drawLists.m_BlendDraws })
		{
			for (const u32 drawIndex : *order)
			{
				drawLists.m_DrawRanges[drawIndex] =
					ChooseDrawRange(viewer, viewer.m_Draws[drawIndex], eye, lodPixelsPerWorldUnit);
			}
		}
		BuildViewerDrawBatchesSystem(drawLists, viewer.m_Draws, viewer.m_Materials, usesGraphMaterial, hasShadow);
		cost.m_DrawListMs = GetMilliseconds(drawListStart, GetTimeInSeconds());

		// The frame's instance rows go into the upload ring now and reach the GPU in one copy pass before the graph runs
		// (FlushUploads below). The transforms go again only after ViewerSetInstanceTransforms changed them.
		if (viewer.m_IsInstanceBufferDirty)
		{
			if (UploadInstanceRows(device, viewer.m_InstanceBuffer, viewer.m_Draws))
			{
				viewer.m_IsInstanceBufferDirty = false;
			}
			else
			{
				CORE_LOG_ERROR("render: the instance transforms could not be uploaded, this frame draws stale ones");
			}
		}
		const u32 instanceIndexBytes = static_cast<u32>(drawLists.m_InstanceIndices.size() * sizeof(u32));
		if (instanceIndexBytes != 0 && !UploadToBuffer
			(
				device,
				viewer.m_InstanceIndexBuffer,
				0,
				drawLists.m_InstanceIndices.data(),
				instanceIndexBytes
			))
		{
			CORE_LOG_ERROR("render: the instance index list could not be uploaded, this frame draws stale instances");
		}

		// The shadow map alone needs a sampler of the viewer; the other slots keep what `samplers` holds.
		const auto fillEnvironment = [&](TextureHandle* bindings, SamplerHandle* samplers)
		{
			bindings[SAMPLER_SLOT_SPECULAR] = viewer.m_SpecularCube;
			bindings[SAMPLER_SLOT_BRDF] = viewer.m_BrdfLut;
			bindings[SAMPLER_SLOT_SHADOW] = viewer.m_ShadowMap;
			samplers[SAMPLER_SLOT_SHADOW] = viewer.m_ShadowSampler;
		};
		// Records the batches of a camera pass: model materials (constants, 13 textures with their own samplers) or the graph
		// material. The camera goes in once per pass (the background's push serves the opaque draws), the frame data once per
		// pipeline bind, a model material only when a batch has another one than the batch before, the graph material's
		// textures once; the instance transforms come from the instance buffer, bound once. Pushes and bindings last until the
		// render pass ends (Device.h), also across a pipeline change, so what a batch skips is still in place.
		enum class DrawPass : u8
		{
			OPAQUE_PASS,
			TRANSMISSION,
			BLEND,
		};
		// The opaque scene of the transmission pass as the atlas texture (SceneColorAtlas.h) and what finds a pixel in it.
		const u32 sceneLevelCount = SceneColorLevelCount(viewer.m_Width, viewer.m_Height);
		TransmissionConstants transmissionConstants = {};
		transmissionConstants.m_ViewProjection = viewProjection;
		transmissionConstants.m_Picture[0] = static_cast<f32>(viewer.m_Width);
		transmissionConstants.m_Picture[1] = static_cast<f32>(viewer.m_Height);
		transmissionConstants.m_Picture[2] = static_cast<f32>(sceneLevelCount);
		const auto recordDraws = [&](
									 const std::vector<ViewerDrawBatch>& batches,
									 DrawPass drawPass,
									 TextureHandle sceneAtlas = {}
								 )
		{
			const bool isBlendPass = drawPass != DrawPass::OPAQUE_PASS; // the camera is pushed again: the pass stands alone
			const bool isTransmissionPass = drawPass == DrawPass::TRANSMISSION;
			BindIndexBuffer(device, viewer.m_Indices, viewer.m_IndexType);
			BindModelVertexStreams(device, viewer);
			// With a ready graph material every draw uses its pipelines (frame constants in fragment slot 1, its parameter block
			// in slot 0, material textures in samplers 0..3); otherwise the model's own materials and pipelines.
			const bool graphDraw = usesGraphMaterial;
			const GraphicsPipelineHandle singleSided = graphDraw
				? viewer.m_GraphPipelines.m_Pipeline
				: (isTransmissionPass ? viewer.m_TransmissionPipeline
									  : (isBlendPass ? viewer.m_BlendPipeline : viewer.m_ModelPipeline));
			const GraphicsPipelineHandle mirrored = graphDraw
				? viewer.m_GraphPipelineMirrored
				: (isTransmissionPass ? viewer.m_TransmissionPipelineMirrored
									  : (isBlendPass ? viewer.m_BlendPipelineMirrored : viewer.m_ModelPipelineMirrored));
			const GraphicsPipelineHandle doubleSided = isTransmissionPass
				? viewer.m_TransmissionPipelineDoubleSided
				: (isBlendPass ? viewer.m_BlendPipelineDoubleSided : viewer.m_ModelPipelineDoubleSided);
			const u32 frameSlot = graphDraw ? GRAPH_UNIFORM_SLOT_FRAME : FRAGMENT_UNIFORM_SLOT_FRAME;
			GraphicsPipelineHandle boundPipeline = singleSided;
			bool pipelineChanged = true;
			u32 boundMaterial = NO_BOUND_MATERIAL;
			// Every draw of a graph material samples the same textures: its slots that hold one, white in the others.
			TextureHandle graphBindings[VIEWER_TEXTURE_SLOT_COUNT];
			SamplerHandle graphSamplers[VIEWER_TEXTURE_SLOT_COUNT] = {};
			if (graphDraw)
			{
				for (u32 slot = 0; slot < PBR_CORE_TEXTURE_COUNT; ++slot)
				{
					const bool hasTexture = slot < MATERIAL_TEXTURE_SLOT_COUNT &&
						core::FindHandlePoolItem(device.m_Textures, viewer.m_GraphTextures[slot]) != nullptr;
					graphBindings[slot] = hasTexture ? viewer.m_GraphTextures[slot] : viewer.m_DefaultWhite;
				}
				fillEnvironment(graphBindings, graphSamplers);
			}

			BindGraphicsPipeline(device, singleSided);
			BindVertexStorageBuffers(device, VERTEX_STORAGE_SLOT_INSTANCES, &viewer.m_InstanceBuffer, 1);
			if (isBlendPass)
			{
				// The background pushed the camera for the opaque draws; this pass does not count on being merged with theirs.
				PushVertexConstants(device, cost, VERTEX_UNIFORM_SLOT_VIEW, &viewConstants, sizeof viewConstants);
			}
			for (const ViewerDrawBatch& batch : batches)
			{
				const ViewerMaterial& material = viewer.m_Materials[batch.m_Material];
				const GraphicsPipelineHandle wantedPipeline = batch.m_Variant == ViewerPipelineVariant::DOUBLE_SIDED
					? doubleSided
					: (batch.m_Variant == ViewerPipelineVariant::MIRRORED ? mirrored : singleSided);

				if (wantedPipeline != boundPipeline)
				{
					boundPipeline = wantedPipeline;
					BindGraphicsPipeline(device, boundPipeline);
					pipelineChanged = true;
				}

				if (pipelineChanged)
				{
					PushFragmentConstants(device, cost, frameSlot, &frameConstants, sizeof frameConstants);
					if (isTransmissionPass)
					{
						PushFragmentConstants
						(
							device,
							cost,
							FRAGMENT_UNIFORM_SLOT_TRANSMISSION,
							&transmissionConstants,
							sizeof transmissionConstants
						);
					}
					if (graphDraw)
					{
						PushFragmentConstants
						(
							device,
							cost,
							0,
							viewer.m_GraphCompile.m_Parameters.data(),
							static_cast<u32>(viewer.m_GraphCompile.m_Parameters.size() * sizeof(f32))
						);
						BindFragmentTextures(device, 0, graphBindings, graphSamplers, VIEWER_TEXTURE_SLOT_COUNT);
					}
					pipelineChanged = false;
				}
				if (!graphDraw && batch.m_Material != boundMaterial)
				{
					boundMaterial = batch.m_Material;
					PushFragmentConstants
					(
						device,
						cost,
						FRAGMENT_UNIFORM_SLOT_MATERIAL,
						&material.m_Constants,
						sizeof material.m_Constants
					);
					TextureHandle bindings[PBR_TRANSMISSION_SAMPLER_COUNT];
					SamplerHandle samplers[PBR_TRANSMISSION_SAMPLER_COUNT] = {}; // an empty one: the texture's own sampler
					for (u32 slot = 0; slot < PBR_TEXTURE_SLOT_COUNT; ++slot)
					{
						bindings[PbrRegisterOfSlot(slot)] = material.m_Textures[slot];
						samplers[PbrRegisterOfSlot(slot)] = viewer.m_Samplers[material.m_Samplers[slot]];
					}
					fillEnvironment(bindings, samplers);
					if (isTransmissionPass)
					{
						bindings[PBR_SCENE_COLOR_REGISTER] = sceneAtlas;
						samplers[PBR_SCENE_COLOR_REGISTER] = viewer.m_PostSampler;
					}
					BindFragmentTextures
					(
						device,
						0,
						bindings,
						samplers,
						isTransmissionPass ? PBR_TRANSMISSION_SAMPLER_COUNT : PBR_MODEL_SAMPLER_COUNT
					);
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
				++cost.m_DrawCalls;
			}
		};

		FrameGraphTexture
			viewerDepth; // created by the Viewer pass, loaded and tested (not written) by the Transparent pass
		AddPass
		(
			graph,
			"Viewer",
			[&](FrameGraphPassBuilder& builder)
			{
				if (hasShadow)
				{
					SampleTexture(builder, shadowTexture);
				}
				FrameGraphAttachmentDesc colorDecl = { .m_HasClear = true };
				for (u32 c = 0; c < 4; ++c)
				{
					colorDecl.m_ClearValue.m_Value[c] = VIEWER_CLEAR_COLOR[c];
				}
				hdrColor = CreateTransientTexture
				(
					builder,
					{ .m_DebugName = "ViewerHdr",
					  .m_Width = viewer.m_Width,
					  .m_Height = viewer.m_Height,
					  .m_Format = VIEWER_HDR_FORMAT }
				);
				WriteColorAttachment(builder, hdrColor, colorDecl);
				viewerDepth = CreateTransientTexture
				(
					builder,
					{ .m_DebugName = "ViewerDepth",
					  .m_Width = viewer.m_Width,
					  .m_Height = viewer.m_Height,
					  .m_Format = TextureFormat::D32F }
				);
				FrameGraphAttachmentDesc depthDecl = { .m_HasClear = true };
				depthDecl.m_ClearValue.m_Value[0] = 1.0f;
				WriteDepthAttachment(builder, viewerDepth, depthDecl);
			},
			[&](const FrameGraphPassContext&)
			{
				// 1. The environment as the background: one triangle over the whole target, no depth.
				{
					TextureHandle bindings[VIEWER_TEXTURE_SLOT_COUNT];
					for (u32 slot = 0; slot < VIEWER_TEXTURE_SLOT_COUNT; ++slot)
					{
						bindings[slot] = viewer.m_DefaultWhite;
					}
					SamplerHandle samplers[VIEWER_TEXTURE_SLOT_COUNT] = {};
					fillEnvironment(bindings, samplers);
					if (!core::IsNullHandle(viewer.m_BackgroundCube))
					{
						bindings[SAMPLER_SLOT_SPECULAR] = viewer.m_BackgroundCube; // the backdrop's own, larger, unfiltered cube
					}
					BindGraphicsPipeline(device, viewer.m_BackgroundPipeline);
					// Uniforms are pushed after the pipeline they belong to is bound (SDL checks the slots against the pipeline).
					PushVertexConstants(device, cost, VERTEX_UNIFORM_SLOT_VIEW, &viewConstants, sizeof viewConstants);
					PushFragmentConstants
					(
						device,
						cost,
						FRAGMENT_UNIFORM_SLOT_FRAME,
						&frameConstants,
						sizeof frameConstants
					);
					BindFragmentTextures(device, 0, bindings, samplers, VIEWER_TEXTURE_SLOT_COUNT);
					Draw(device, 3, 1, 0, 0);
					++cost.m_DrawCalls;
				}
				// 2. The opaque and alpha-masked instances: one instanced draw per batch.
				recordDraws(drawLists.m_OpaqueBatches, DrawPass::OPAQUE_PASS);
			}
		);
		// These outlive the `if` below: the passes added inside it run later, in ExecuteFrameGraph, and capture them by reference.
		// Declared inside the block they would be dead stack by then (a Release-only crash: Debug keeps the slots intact).
		// The blurred chain of the opaque scene: level 1 is a 13-tap downsample of the scene, each next level one of the level
		// before (Post.hlsl PSSceneDown). Every level is a texture of its own: a render pass draws into one level of one texture.
		FrameGraphTexture sceneLevels[SCENE_COLOR_MAX_LEVELS];
		char sceneNames[SCENE_COLOR_MAX_LEVELS][24];
		const auto recordSceneCopy = [&](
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
				sampler = viewer.m_PostSampler;
			}
			BindGraphicsPipeline(device, pipeline);
			PushFragmentConstants(device, cost, 0, &constants, sizeof constants);
			BindFragmentTextures(device, 0, textures, samplers, textureCount);
			Draw(device, 3, 1, 0, 0);
			++cost.m_PostPasses;
		};
		FrameGraphTexture sceneAtlas;
		if (!drawLists.m_TransmissionBatches.empty())
		{
			for (u32 level = 1; level < sceneLevelCount; ++level)
			{
				AddPass
				(
					graph,
					"SceneDown",
					[&, level](FrameGraphPassBuilder& builder)
					{
						SampleTexture(builder, level == 1 ? hdrColor : sceneLevels[level - 1]);
						std::snprintf(sceneNames[level], sizeof sceneNames[level], "ViewerSceneLevel%u", level);
						sceneLevels[level] = CreateTransientTexture
						(
							builder,
							{ .m_DebugName = sceneNames[level],
							  .m_Width = SceneColorLevelExtent(viewer.m_Width, level),
							  .m_Height = SceneColorLevelExtent(viewer.m_Height, level),
							  .m_Format = VIEWER_HDR_FORMAT }
						);
						WriteColorAttachment(builder, sceneLevels[level], {});
					},
					[&, level](const FrameGraphPassContext& context)
					{
						TextureHandle textures[SCENE_ATLAS_SAMPLER_COUNT] = {};
						textures[0] = ResolveGraphTexture(context, level == 1 ? hdrColor : sceneLevels[level - 1]);
						recordSceneCopy
						(
							viewer.m_SceneDownPipeline,
							ViewerPostConstants{},
							SceneColorLevelExtent(viewer.m_Width, level - 1),
							SceneColorLevelExtent(viewer.m_Height, level - 1),
							textures,
							1
						);
					}
				);
			}
			AddPass
			(
				graph,
				"SceneAtlas",
				[&](FrameGraphPassBuilder& builder)
				{
					SampleTexture(builder, hdrColor);
					for (u32 level = 1; level < sceneLevelCount; ++level)
					{
						SampleTexture(builder, sceneLevels[level]);
					}
					sceneAtlas = CreateTransientTexture
					(
						builder,
						{ .m_DebugName = "ViewerSceneAtlas",
						  .m_Width = SceneColorAtlasWidth(viewer.m_Width),
						  .m_Height = viewer.m_Height,
						  .m_Format = VIEWER_HDR_FORMAT }
					);
					WriteColorAttachment(builder, sceneAtlas, {});
				},
				[&](const FrameGraphPassContext& context)
				{
					// A slot of a level this picture has no use for reads the scene again: every slot must hold a texture.
					const TextureHandle scene = ResolveGraphTexture(context, hdrColor);
					TextureHandle textures[SCENE_ATLAS_SAMPLER_COUNT];
					for (u32 slot = 0; slot < SCENE_ATLAS_SAMPLER_COUNT; ++slot)
					{
						textures[slot] = scene;
					}
					for (u32 level = 1; level < sceneLevelCount; ++level)
					{
						textures[SCENE_ATLAS_FIRST_LEVEL_SLOT + level - 1] = ResolveGraphTexture(context, sceneLevels[level]);
					}
					ViewerPostConstants constants = {};
					constants.m_Threshold[0] = static_cast<f32>(viewer.m_Width);
					constants.m_Threshold[1] = static_cast<f32>(viewer.m_Height);
					constants.m_Threshold[2] = static_cast<f32>(sceneLevelCount);
					recordSceneCopy
					(
						viewer.m_SceneAtlasPipeline,
						constants,
						viewer.m_Width,
						viewer.m_Height,
						textures,
						SCENE_ATLAS_SAMPLER_COUNT
					);
				}
			);
			// The transmission pass: same colour and depth attachments, loaded; the surfaces refract the atlas of the opaque scene.
			AddPass
			(
				graph,
				"Transmission",
				[&](FrameGraphPassBuilder& builder)
				{
					if (hasShadow)
					{
						SampleTexture(builder, shadowTexture);
					}
					SampleTexture(builder, sceneAtlas);
					WriteColorAttachment(builder, hdrColor, { .m_KeepsContents = true });
					WriteDepthAttachment(builder, viewerDepth, { .m_KeepsContents = true });
				},
				[&](const FrameGraphPassContext& context)
				{
					recordDraws(drawLists.m_TransmissionBatches, DrawPass::TRANSMISSION, ResolveGraphTexture(context, sceneAtlas));
				}
			);
		}
		if (!drawLists.m_BlendBatches.empty())
		{
			// The transparent pass: same colour and depth attachments, loaded; it only reads the depth the opaque pass wrote
			// (the blend pipelines have depth writes off). The compiler merges it into the Viewer render pass.
			AddPass
			(
				graph,
				"Transparent",
				[&](FrameGraphPassBuilder& builder)
				{
					if (hasShadow)
					{
						SampleTexture(builder, shadowTexture);
					}
					WriteColorAttachment(builder, hdrColor, { .m_KeepsContents = true });
					WriteDepthAttachment(builder, viewerDepth, { .m_KeepsContents = true });
				},
				[&](const FrameGraphPassContext&)
				{
					recordDraws(drawLists.m_BlendBatches, DrawPass::BLEND);
				}
			);
		}
		// Post-processing: bloom levels (each half the size of the one before, the first half the picture), then the composite that
		// adds the bloom to the scene, applies exposure and the tone curve and writes the RGBA8 picture.
		const ViewerBloomSettings& bloom = viewer.m_Bloom;
		const u32 bloomLevels = bloom.m_IsEnabled && bloom.m_Intensity > 0.0f
			? ViewerBloomLevelCount(viewer.m_Width, viewer.m_Height, bloom.m_LevelCount)
			: 0;
		ViewerPostConstants postConstants = {};
		postConstants.m_ExposureBloom[0] = view.m_Exposure;
		postConstants.m_ExposureBloom[1] = bloomLevels != 0 ? bloom.m_Intensity : 0.0f;
		postConstants.m_ExposureBloom[2] = bloom.m_Scatter;
		postConstants.m_Threshold[0] = bloom.m_Threshold;
		postConstants.m_Threshold[1] = bloom.m_Knee;
		// Fullscreen draw of one post pass: its pipeline, constants (the first texture's texel size in m_Texel) and 1 or 2 textures.
		const auto recordPost = [&](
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
			const SamplerHandle samplers[2] = { viewer.m_PostSampler, viewer.m_PostSampler };
			BindGraphicsPipeline(device, pipeline);
			PushFragmentConstants(device, cost, 0, &constants, sizeof constants);
			BindFragmentTextures(device, 0, textures, samplers, core::IsNullHandle(second) ? 1 : 2);
			Draw(device, 3, 1, 0, 0);
			++cost.m_PostPasses;
		};
		char bloomNames[2][VIEWER_MAX_BLOOM_LEVELS][24];
		FrameGraphTexture bloomDown[VIEWER_MAX_BLOOM_LEVELS];
		FrameGraphTexture bloomUp[VIEWER_MAX_BLOOM_LEVELS]; // the last level is its own down level: nothing coarser to add
		const auto declareLevel = [&](FrameGraphPassBuilder& builder, u32 level, bool isUp)
		{
			char* name = bloomNames[isUp ? 1 : 0][level];
			std::snprintf(name, sizeof bloomNames[0][0], isUp ? "ViewerBloomUp%u" : "ViewerBloomDown%u", level);
			FrameGraphTexture& texture = isUp ? bloomUp[level] : bloomDown[level];
			texture = CreateTransientTexture
			(
				builder,
				{ .m_DebugName = name,
				  .m_Width = BloomLevelExtent(viewer.m_Width, level),
				  .m_Height = BloomLevelExtent(viewer.m_Height, level),
				  .m_Format = VIEWER_HDR_FORMAT }
			);
			WriteColorAttachment(builder, texture, {});
		};
		for (u32 level = 0; level < bloomLevels; ++level)
		{
			AddPass
			(
				graph,
				level == 0 ? "BloomBright" : "BloomDown",
				[&, level](FrameGraphPassBuilder& builder)
				{
					SampleTexture(builder, level == 0 ? hdrColor : bloomDown[level - 1]);
					declareLevel(builder, level, false);
				},
				[&, level](const FrameGraphPassContext& context)
				{
					recordPost
					(
						level == 0 ? viewer.m_BloomBrightPipeline : viewer.m_BloomDownPipeline,
						postConstants,
						level == 0 ? viewer.m_Width : BloomLevelExtent(viewer.m_Width, level - 1),
						level == 0 ? viewer.m_Height : BloomLevelExtent(viewer.m_Height, level - 1),
						ResolveGraphTexture(context, level == 0 ? hdrColor : bloomDown[level - 1]),
						TextureHandle{}
					);
				}
			);
		}
		if (bloomLevels != 0)
		{
			bloomUp[bloomLevels - 1] = bloomDown[bloomLevels - 1];
		}
		for (u32 step = 1; step < bloomLevels; ++step)
		{
			const u32 level = bloomLevels - 1 - step; // from the second coarsest level up to the first
			AddPass
			(
				graph,
				"BloomUp",
				[&, level](FrameGraphPassBuilder& builder)
				{
					SampleTexture(builder, bloomUp[level + 1]);
					SampleTexture(builder, bloomDown[level]);
					declareLevel(builder, level, true);
				},
				[&, level](const FrameGraphPassContext& context)
				{
					recordPost
					(
						viewer.m_BloomUpPipeline,
						postConstants,
						BloomLevelExtent(viewer.m_Width, level + 1),
						BloomLevelExtent(viewer.m_Height, level + 1),
						ResolveGraphTexture(context, bloomUp[level + 1]),
						ResolveGraphTexture(context, bloomDown[level])
					);
				}
			);
		}
		AddPass
		(
			graph,
			"Composite",
			[&](FrameGraphPassBuilder& builder)
			{
				SampleTexture(builder, hdrColor);
				if (bloomLevels != 0)
				{
					SampleTexture(builder, bloomUp[0]);
				}
				WriteColorAttachment(builder, target, {});
			},
			[&](const FrameGraphPassContext& context)
			{
				const TextureHandle scene = ResolveGraphTexture(context, hdrColor);
				recordPost
				(
					viewer.m_CompositePipeline,
					postConstants,
					viewer.m_Width,
					viewer.m_Height,
					scene,
					bloomLevels != 0 ? ResolveGraphTexture(context, bloomUp[0]) : scene
				);
			}
		);
		if (pixels != nullptr)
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
		const bool isGraphValid = CompileFrameGraph(graph, viewer.m_FrameGraphPool);
		const f64 recordStart = GetTimeInSeconds();
		cost.m_GraphMs = GetMilliseconds(graphStart, recordStart) - cost.m_DrawListMs;
		if (isGraphValid)
		{
			FlushUploads(device); // the instance rows and indices must be on the GPU before the passes read them
			// The viewer's passes have no prepare step and it holds no job system.
			executed =
				ExecuteFrameGraph(graph, viewer.m_FrameGraphPool, viewer.m_FrameGraphGpuPool, device, RenderContext{});
			TrimGpuPool(viewer.m_FrameGraphPool, viewer.m_FrameGraphGpuPool, device);
		}
		else
		{
			CORE_LOG_ERROR("render: viewer frame graph invalid: %s", DescribeFrameGraph(graph).c_str());
		}
		const f64 submitStart = GetTimeInSeconds();
		cost.m_RecordMs = GetMilliseconds(recordStart, submitStart);
		const bool isSubmitted = EndFrame(device, executed.m_ReadbackTexture, pixels);
		const f64 frameEnd = GetTimeInSeconds();
		cost.m_SubmitMs = GetMilliseconds(submitStart, frameEnd);
		cost.m_TotalMs = GetMilliseconds(setupStart, frameEnd);
		return isSubmitted && executed.m_Ok;
	}
} // namespace render
