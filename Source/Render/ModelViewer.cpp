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
#include "ModelImages.h"
#include "PackedVertex.h"
#include "SceneColorAtlas.h"
#include "ShaderBlobs.h"
#include "TextureCache.h"
#include "TextureUpload.h"

#include "Core/Assert.h"
#include "Core/Hash.h"
#include "Core/Log.h"
#include "Profile/Profile.h"

namespace
{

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
	constexpr u32 INSTANCE_UPLOAD_CHUNK_ROWS = render::UPLOAD_RING_BYTES / 4 / sizeof(DrawConstantsVertex);

	// t8
	constexpr u32 SAMPLER_SLOT_FIRST_EXTENSION =
		render::PBR_ENVIRONMENT_FIRST_REGISTER + render::PBR_ENVIRONMENT_REGISTER_COUNT;
	static_assert(render::PBRRegisterOfSlot(render::PBR_SLOT_SPECULAR) == SAMPLER_SLOT_FIRST_EXTENSION);
	static_assert(render::PBRRegisterOfSlot(render::PBR_SLOT_SHEEN) + 1 == render::PBR_MODEL_SAMPLER_COUNT);
	constexpr u32 FRAGMENT_UNIFORM_COUNT_MODEL = 2; // frame constants, material constants
	// the transmission pass's own constants
	constexpr u32 FRAGMENT_UNIFORM_SLOT_TRANSMISSION = 2;
	constexpr u32 FRAGMENT_UNIFORM_COUNT_TRANSMISSION = 3;
	// Fragment samplers of the pass that blurs and packs the opaque scene: the scene, an unused second slot (Post.hlsl g_Second) and
	// the chain's levels 1 to SCENE_COLOR_MAX_LEVELS - 1.
	constexpr u32 SCENE_ATLAS_SAMPLER_COUNT = 2 + render::SCENE_COLOR_MAX_LEVELS - 1;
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
	void DestroyGraphMaterialPipelines(render::Device& device, const render::GraphMaterialPipelines& pipelines)
	{
		DestroyGraphicsPipeline(device, pipelines.m_Pipeline);
		DestroyShader(device, pipelines.m_FragmentShader);
	}

	// The vertex layout of every pipeline that uses VSModel / VSShadow / VSShadowMask: one stream of PackedVertex and one
	// per-instance stream of instance buffer rows, the attributes at the locations of VertexInput in Shaders/PBR.hlsl.
	void FillModelVertexLayout(render::GraphicsPipelineDesc& desc)
	{
		desc.m_Slots[0] = { .m_Stride = sizeof(render::PackedVertex), .m_IsPerInstance = false };
		desc.m_Slots[VERTEX_SLOT_INSTANCE_INDEX] = { .m_Stride = INSTANCE_INDEX_STRIDE,
			.m_IsPerInstance = true };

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

	render::SamplerAddressMode ToDevice(render::SamplerWrap wrap)
	{
		switch (wrap)
		{
			case render::SamplerWrap::MIRRORED_REPEAT: return render::SamplerAddressMode::MIRRORED_REPEAT;
			case render::SamplerWrap::CLAMP_TO_EDGE: return render::SamplerAddressMode::CLAMP_TO_EDGE;
			default: return render::SamplerAddressMode::REPEAT;
		}
	}

	render::SamplerFilterMode ToDevice(render::SamplerFilter filter)
	{
		return filter == render::SamplerFilter::NEAREST ? render::SamplerFilterMode::NEAREST
														: render::SamplerFilterMode::LINEAR;
	}

	// A device sampler for a glTF sampler: wrap per axis, min / mag filter, mip filter, and no mip reads when the glTF
	// minification filter has no mipmap part. Invalid on failure (the binding then keeps the texture's own sampler).
	render::SamplerHandle CreateViewerSampler(render::Device& device, const render::ModelSampler& sampler)
	{
		return CreateSampler
		(
			device,
			{
				.m_DebugName = "ModelSampler",
				.m_MinFilter = ToDevice(sampler.m_MinFilter),
				.m_MagFilter = ToDevice(sampler.m_MagFilter),
				.m_MipFilter = ToDevice(sampler.m_MipFilter),
				.m_AddressU = ToDevice(sampler.m_WrapU),
				.m_AddressV = ToDevice(sampler.m_WrapV),
				.m_AddressW = render::SamplerAddressMode::REPEAT,
				.m_UsesMips = sampler.m_UsesMips,
			}
		);
	}

	[[nodiscard]] render::ShaderHandle LoadShader(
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

	// Rows of the inverse transpose of the linear part of `world`, up to a positive factor which the shader removes by
	// normalising: the cofactor matrix, negated for a mirroring transform (the cofactors carry the determinant's sign,
	// and normals would point into the surface). The fourth column is 0.
	void ComputeNormalRows(const core::Affine& world, f32 (&rows)[12])
	{
		const core::Vec3 r0 =
		{
			.x = world.m_Values[0],
			.y = world.m_Values[1],
			.z = world.m_Values[2],
		};

		const core::Vec3 r1 =
		{
			.x = world.m_Values[4],
			.y = world.m_Values[5],
			.z = world.m_Values[6],
		};

		const core::Vec3 r2 =
		{
			.x = world.m_Values[8],
			.y = world.m_Values[9],
			.z = world.m_Values[10],
		};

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
	bool UploadInstanceRows(render::Device& device, render::BufferHandle buffer, std::span<const render::ViewerDraw> draws)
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
				const render::ViewerDraw& draw = draws[first + i];
				std::memcpy(rows[i].m_WorldRows, draw.m_WorldFromLocal.m_Values, sizeof rows[i].m_WorldRows);

				std::memcpy(rows[i].m_NormalRows, draw.m_NormalRows, sizeof rows[i].m_NormalRows);
			}
		}

		return true;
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

	// Everything that belongs to the loaded model, set aside while its replacement is built (ViewerSetModel).
	struct LoadedModel
	{
		core::Array<render::TextureHandle> m_ModelTextures;
		render::BufferHandle m_Vertices;
		render::BufferHandle m_Indices;
		render::BufferHandle m_InstanceBuffer;
		render::BufferHandle m_InstanceIndexBuffer;
		bool m_IsInstanceBufferDirty = false;
		render::IndexType m_IndexType = render::IndexType::UINT32;
		core::Array<render::SamplerHandle> m_Samplers;
		core::Array<render::ViewerDraw> m_Draws;
		core::Array<render::ViewerLODRange> m_LodRanges;
		core::Array<f32> m_LodErrors;
		core::Array<render::ViewerMaterial> m_Materials;
		core::Array<render::LightHandle> m_ModelLights;
	};

	LoadedModel MoveModel(render::ModelViewer& viewer)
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

	void RestoreModel(render::ModelViewer& viewer, LoadedModel&& model)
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

	void DestroyModel(render::ModelViewer& viewer, LoadedModel& model)
	{
		render::Device& device = *viewer.m_Device;

		for (const render::TextureHandle texture : model.m_ModelTextures)
		{
			DestroyTexture(device, texture);
		}

		DestroyBuffer(device, model.m_Vertices);
		DestroyBuffer(device, model.m_Indices);
		DestroyBuffer(device, model.m_InstanceBuffer);
		DestroyBuffer(device, model.m_InstanceIndexBuffer);

		for (const render::SamplerHandle sampler : model.m_Samplers)
		{
			DestroySampler(device, sampler);
		}
	}

	void ReleaseModel(render::ModelViewer& viewer)
	{
		render::Device& device = *viewer.m_Device;

		for (const render::TextureHandle texture : viewer.m_ModelTextures)
		{
			DestroyTexture(device, texture);
		}

		core::Clear(viewer.m_ModelTextures);
		DestroyBuffer(device, viewer.m_Vertices);
		DestroyBuffer(device, viewer.m_Indices);
		DestroyBuffer(device, viewer.m_InstanceBuffer);
		DestroyBuffer(device, viewer.m_InstanceIndexBuffer);
		viewer.m_Vertices = {};
		viewer.m_Indices = {};
		viewer.m_InstanceBuffer = {};
		viewer.m_InstanceIndexBuffer = {};
		viewer.m_IsInstanceBufferDirty = false;

		for (const render::SamplerHandle sampler : viewer.m_Samplers)
		{
			DestroySampler(device, sampler);
		}

		core::Clear(viewer.m_Samplers);
		core::Clear(viewer.m_Draws);
		core::Clear(viewer.m_LodRanges);
		core::Clear(viewer.m_LodErrors);
		core::Clear(viewer.m_Materials);

		for (const render::LightHandle light : viewer.m_ModelLights)
		{
			RemoveLight(viewer.m_Lights, light);
		}

		core::Clear(viewer.m_ModelLights);
	}

	// Without its environment the viewer draws nothing (ViewerRender), rather than light the model from textures that
	// hold no data.
	void ReleaseEnvironment(render::ModelViewer& viewer)
	{
		DestroyTexture(*viewer.m_Device, viewer.m_SpecularCube);
		DestroyTexture(*viewer.m_Device, viewer.m_BackgroundCube);
		DestroyTexture(*viewer.m_Device, viewer.m_BrdfLut);
		viewer.m_SpecularCube = {};
		viewer.m_BackgroundCube = {};
		viewer.m_BrdfLut = {};
	}

	render::TextureHandle CreateViewerColorTarget(render::Device& device, u32 width, u32 height)
	{
		return CreateTexture
		(
			device,
			{
				.m_DebugName = "ViewerColor",
				.m_Width = width,
				.m_Height = height,
				.m_Format = render::TextureFormat::RGBA8,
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
    float2 uv1 : TEXCOORD3;
    float4 worldTangent : TEXCOORD4;
    float worldScale : TEXCOORD5; // negative when the instance mirrors
};

#ifndef PRISMLAB_SURFACE_ALPHA
#define PRISMLAB_SURFACE_ALPHA 1.0
#endif

float4 PSGraph(GraphVaryings v, bool isFrontFace : SV_IsFrontFace) : SV_Target0
{
    // As ShadeModel of PBR.hlsl: the pipeline for both sides takes counter-clockwise fronts for every instance.
    const bool isBackFacing = g_Frame.lightInfo.w > 0.0 && isFrontFace == (v.worldScale < 0.0);
    MaterialInputs mi;
    mi.uv = v.uv;
    mi.normal = normalize(v.worldNormal) * (isBackFacing ? -1.0 : 1.0);
    mi.position = v.worldPosition;
    mi.view = normalize(g_Frame.cameraPosition.xyz - v.worldPosition);
    const MaterialSurface s = EvaluateMaterial(mi);
    const float ior = max(s.specular_ior, 1.0);
    const float f0Dielectric = ((ior - 1.0) / (ior + 1.0)) * ((ior - 1.0) / (ior + 1.0));
    const float3 n = dot(s.geometry_normal, s.geometry_normal) > 0.0 ? normalize(s.geometry_normal) : mi.normal;
    const float3 color = ShadePbr(s.base_color, saturate(s.base_metalness), clamp(s.specular_roughness, 0.04, 1.0), f0Dielectric, v.worldPosition, n, mi.view, 1.0, s.emission_color);
    return float4(StorableRadiance(color), PRISMLAB_SURFACE_ALPHA);
}
)";

	f32 GetMilliseconds(f64 fromSeconds, f64 toSeconds)
	{
		return static_cast<f32>((toSeconds - fromSeconds) * 1000.0);
	}

	// Every uniform push of ViewerRender goes through these three, so ViewerFrameCost counts all of them.
	void PushVertexConstants(render::Device& device, render::ViewerFrameCost& cost, u32 slot, const void* data, u32 size)
	{
		render::PushVertexUniforms(device, slot, data, size);
		++cost.m_UniformPushes;
		cost.m_VertexUniformBytes += size;
	}

	void PushFragmentConstants(render::Device& device, render::ViewerFrameCost& cost, u32 slot, const void* data, u32 size)
	{
		render::PushFragmentUniforms(device, slot, data, size);
		++cost.m_UniformPushes;
		cost.m_FragmentUniformBytes += size;
	}

	// Counts one instanced draw of a batch and the triangles of all its instances.
	void CountBatchDraw(render::ViewerFrameCost& cost, const render::ViewerDrawBatch& batch)
	{
		constexpr u32 TRIANGLE_CORNERS = 3;
		++cost.m_DrawCalls;
		cost.m_TrianglesSubmitted += static_cast<u64>(batch.m_IndexCount / TRIANGLE_CORNERS) * batch.m_InstanceCount;
	}

	// Level of detail: the coarsest simplified level whose error stays under viewer.m_LodMaxErrorPixels at the draw's distance,
	// or the full mesh.
	render::ViewerIndexRange ChooseDrawRange(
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

				return { .m_FirstIndex = range.m_FirstIndex,
					.m_IndexCount = range.m_IndexCount };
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
} // namespace

namespace render
{
	static void LoadViewerModelShaders(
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

	static void LoadViewerPostShaders(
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

	static void CreateViewerPostPipelines(render::ModelViewer& viewer, render::Device& device)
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

	static void CreateViewerModelPipelines(render::ModelViewer& viewer, render::Device& device)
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

	static void CreateViewerBackgroundAndDefaults(render::ModelViewer& viewer, render::Device& device)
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

	static bool HasBehindGlassResources(const render::ModelViewer& viewer)
	{
		const bool hasBehindGlassPipeline = !core::IsNullHandle(viewer.m_BehindGlassPipeline);
		const bool hasGlassDepthPipeline = !core::IsNullHandle(viewer.m_GlassDepthPipeline);
		const bool hasGlassDepthSampler = !core::IsNullHandle(viewer.m_GlassDepthSampler);

		return hasBehindGlassPipeline && hasGlassDepthPipeline && hasGlassDepthSampler;
	}

	static void DestroyBehindGlassResources(render::ModelViewer& viewer, render::Device& device)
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
	static void EnsureBehindGlassResources(render::ModelViewer& viewer, core::Allocator allocator)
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

	static bool HasAllViewerResources(const render::ModelViewer& viewer)
	{
		const bool hasModelVertexShader = !core::IsNullHandle(viewer.m_ModelVertexShader);
		const bool hasModelFragment = !core::IsNullHandle(viewer.m_ModelFragment);
		const bool hasBackgroundVertex = !core::IsNullHandle(viewer.m_BackgroundVertex);
		const bool hasBackgroundFragment = !core::IsNullHandle(viewer.m_BackgroundFragment);
		const bool hasMaskedFragment = !core::IsNullHandle(viewer.m_MaskedFragment);
		const bool hasModelShaders = hasModelVertexShader && hasModelFragment && hasMaskedFragment;
		const bool hasBackgroundShaders = hasBackgroundVertex && hasBackgroundFragment;
		const bool hasShaders = hasModelShaders && hasBackgroundShaders;

		const bool hasModelPipeline = !core::IsNullHandle(viewer.m_ModelPipeline);
		const bool hasModelPipelineDoubleSided = !core::IsNullHandle(viewer.m_ModelPipelineDoubleSided);
		const bool hasModelPipelineMirrored = !core::IsNullHandle(viewer.m_ModelPipelineMirrored);
		const bool hasModelPipelines = hasModelPipeline && hasModelPipelineDoubleSided && hasModelPipelineMirrored;

		const bool hasMaskedPipeline = !core::IsNullHandle(viewer.m_MaskedPipeline);
		const bool hasMaskedPipelineDoubleSided = !core::IsNullHandle(viewer.m_MaskedPipelineDoubleSided);
		const bool hasMaskedPipelineMirrored = !core::IsNullHandle(viewer.m_MaskedPipelineMirrored);
		const bool hasMaskedPipelines = hasMaskedPipeline && hasMaskedPipelineDoubleSided && hasMaskedPipelineMirrored;

		const bool hasBlendPipeline = !core::IsNullHandle(viewer.m_BlendPipeline);
		const bool hasBlendPipelineDoubleSided = !core::IsNullHandle(viewer.m_BlendPipelineDoubleSided);
		const bool hasBlendPipelineMirrored = !core::IsNullHandle(viewer.m_BlendPipelineMirrored);
		const bool hasBlendPipelines = hasBlendPipeline && hasBlendPipelineDoubleSided && hasBlendPipelineMirrored;

		const bool hasShadowPipeline = !core::IsNullHandle(viewer.m_ShadowPipeline);
		const bool hasShadowMap = !core::IsNullHandle(viewer.m_ShadowMap);
		const bool hasShadowSampler = !core::IsNullHandle(viewer.m_ShadowSampler);
		const bool hasShadowMaskPipeline = !core::IsNullHandle(viewer.m_ShadowMaskPipeline);
		const bool hasShadowResources = hasShadowPipeline && hasShadowMap && hasShadowSampler && hasShadowMaskPipeline;

		const bool hasBackgroundPipeline = !core::IsNullHandle(viewer.m_BackgroundPipeline);
		const bool hasColorTarget = !core::IsNullHandle(viewer.m_ColorTarget);
		const bool hasDefaultWhite = !core::IsNullHandle(viewer.m_DefaultWhite);
		const bool hasDefaultNormal = !core::IsNullHandle(viewer.m_DefaultNormal);
		const bool hasBaseResources = hasBackgroundPipeline && hasColorTarget && hasDefaultWhite && hasDefaultNormal;

		const bool hasBloomBrightPipeline = !core::IsNullHandle(viewer.m_BloomBrightPipeline);
		const bool hasBloomDownPipeline = !core::IsNullHandle(viewer.m_BloomDownPipeline);
		const bool hasBloomUpPipeline = !core::IsNullHandle(viewer.m_BloomUpPipeline);
		const bool hasCompositePipeline = !core::IsNullHandle(viewer.m_CompositePipeline);
		const bool hasPostSampler = !core::IsNullHandle(viewer.m_PostSampler);
		const bool hasBloomPipelines = hasBloomBrightPipeline && hasBloomDownPipeline && hasBloomUpPipeline;
		const bool hasPostResources = hasBloomPipelines && hasCompositePipeline && hasPostSampler;

		const bool hasTransmissionPipeline = !core::IsNullHandle(viewer.m_TransmissionPipeline);
		const bool hasTransmissionPipelineDoubleSided = !core::IsNullHandle(viewer.m_TransmissionPipelineDoubleSided);
		const bool hasTransmissionPipelineMirrored = !core::IsNullHandle(viewer.m_TransmissionPipelineMirrored);
		const bool hasSceneDownPipeline = !core::IsNullHandle(viewer.m_SceneDownPipeline);
		const bool hasSceneAtlasPipeline = !core::IsNullHandle(viewer.m_SceneAtlasPipeline);
		const bool hasTransmissionCore = hasTransmissionPipeline && hasTransmissionPipelineMirrored;
		const bool hasSceneAtlas = hasSceneDownPipeline && hasSceneAtlasPipeline;
		const bool hasTransmission = hasTransmissionCore && hasTransmissionPipelineDoubleSided && hasSceneAtlas;

		const bool hasForwardPipelines = hasModelPipelines && hasMaskedPipelines && hasBlendPipelines;
		const bool hasExtraResources = hasShadowResources && hasPostResources && hasTransmission;

		return hasShaders && hasBaseResources && hasForwardPipelines && hasExtraResources;
	}

	TextureFormat ChooseViewerHDRFormat(const Capabilities& capabilities, ViewerHDRFormat request)
	{
		const bool canUsePacked = capabilities.m_SupportsRg11b10fColor;

		switch (request)
		{
			case ViewerHDRFormat::RGBA16F: return VIEWER_HDR_FORMAT;
			case ViewerHDRFormat::RG11B10F: return canUsePacked ? VIEWER_PACKED_HDR_FORMAT : VIEWER_HDR_FORMAT;
			case ViewerHDRFormat::AUTO: break;
		}

		const bool isTileGpu = HasTier(capabilities, DEVICE_TIER_TRANSIENT);

		return isTileGpu && canUsePacked ? VIEWER_PACKED_HDR_FORMAT : VIEWER_HDR_FORMAT;
	}

	bool CreateModelViewer(
		render::ModelViewer& viewer,
		render::Device& device,
		u32 width,
		u32 height,
		const char* shaderDirectory,
		core::Allocator allocator,
		ViewerHDRFormat hdrFormat
	)
	{
		viewer = render::ModelViewer(allocator);
		viewer.m_Device = &device;
		// before any pipeline: every HDR pipeline and frame-graph texture uses it
		viewer.m_HdrFormat = ChooseViewerHDRFormat(device.m_Capabilities, hdrFormat);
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

	bool ResizeModelViewer(render::ModelViewer& viewer, u32 width, u32 height)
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
		const render::TextureHandle resized = CreateViewerColorTarget(*viewer.m_Device, width, height);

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

	void DestroyModelViewer(render::ModelViewer& viewer)
	{
		if (viewer.m_Device != nullptr)
		{
			render::Device& device = *viewer.m_Device;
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
			DestroyGraphicsPipeline(device, viewer.m_MaskedPipeline);
			DestroyGraphicsPipeline(device, viewer.m_MaskedPipelineDoubleSided);
			DestroyGraphicsPipeline(device, viewer.m_MaskedPipelineMirrored);
			// before the set's fragment shader
			DestroyGraphicsPipeline(device, viewer.m_GraphPipelineMirrored);
			DestroyGraphicsPipeline(device, viewer.m_GraphPipelineDoubleSided);

			DestroyGraphMaterialPipelines(device, viewer.m_GraphPipelines);

			for (const render::TextureHandle texture : viewer.m_GraphTextures)
			{
				DestroyTexture(device, texture);
			}

			DestroyGraphicsPipeline(device, viewer.m_BackgroundPipeline);
			DestroyShader(device, viewer.m_ModelVertexShader);
			DestroyShader(device, viewer.m_ModelFragment);
			DestroyShader(device, viewer.m_MaskedFragment);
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
			DestroyBehindGlassResources(viewer, device);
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

		// the allocator stays: the viewer can be created again
		viewer = render::ModelViewer(viewer.m_Allocator);
	}

	void ViewerSetInstanceTransforms(
		render::ModelViewer& viewer,
		std::span<const core::Affine> worlds,
		std::span<const u8> shown
	)
	{
		const size_t count = std::min(static_cast<size_t>(viewer.m_Draws.m_Count), worlds.size());
		++viewer.m_ContentRevision;
		viewer.m_IsInstanceBufferDirty = true; // the next ViewerRender uploads the rows again

		for (size_t i = 0; i < count; ++i)
		{
			render::ViewerDraw& draw = viewer.m_Draws[i];
			draw.m_WorldFromLocal = worlds[i];
			draw.m_WorldScale = core::MaxAxisScale(worlds[i]);
			ComputeNormalRows(worlds[i], draw.m_NormalRows);
			draw.m_WorldCenter = core::TransformPoint(worlds[i], draw.m_LocalCenter);
			draw.m_IsVisible = i >= shown.size() || shown[i] != 0;
		}

		viewer.m_GrownBoundingSphere = GrowViewerBoundingSphere(viewer.m_BoundingSphere, core::AsSpan(viewer.m_Draws));
	}

	// Appends `values` to `indices`; false when the allocator is out of memory (the array is then unchanged).
	static bool AppendIndices(core::Array<u32>& indices, const std::vector<u32>& values)
	{
		const u64 first = indices.m_Count;

		if (!core::SetCount(indices, first + values.size()))
		{
			return false;
		}

		std::copy(values.begin(), values.end(), indices.m_Items + first);

		return true;
	}

	// Room for every record the model adds to the viewer (draws, materials, samplers, LOD tables, textures, lights), so that
	// the pushes that fill them cannot fail. False when the viewer's allocator is out of memory.
	bool ReserveModelRecords(render::ModelViewer& viewer, const ModelAsset& model)
	{
		u64 lodCount = 0;

		for (const ModelPrimitive& primitive : model.m_Primitives)
		{
			lodCount += primitive.m_Lods.size();
		}

		// one sampler and one material more than the file has: the defaults
		if (!core::Reserve(viewer.m_ModelTextures, model.m_Images.size()))
		{
			return false;
		}

		if (!core::Reserve(viewer.m_Samplers, model.m_Samplers.size() + 1))
		{
			return false;
		}

		if (!core::Reserve(viewer.m_Materials, model.m_Materials.size() + 1))
		{
			return false;
		}

		if (!core::Reserve(viewer.m_Draws, model.m_Instances.size()))
		{
			return false;
		}

		if (!core::Reserve(viewer.m_LodRanges, lodCount))
		{
			return false;
		}

		if (!core::Reserve(viewer.m_LodErrors, lodCount))
		{
			return false;
		}

		return core::Reserve(viewer.m_ModelLights, model.m_Lights.size());
	}

	// Appends every primitive's indices (and its simplified levels) to one index buffer and sets the largest vertex count
	// of any primitive; false when an allocator is out of memory. The viewer's LOD arrays must be reserved first
	// (ReserveModelRecords).
	bool BuildModelIndices(
		render::ModelViewer& viewer,
		const ModelAsset& model,
		const core::Array<u32>& baseVertices,
		core::Array<u32>& indices,
		core::Array<render::ViewerDraw>& primitiveSlices,
		size_t& largestVertexCount
	)
	{
		u64 indexTotal = 0;

		for (const ModelPrimitive& primitive : model.m_Primitives)
		{
			indexTotal += primitive.m_Mesh.m_Indices.size() + primitive.m_LodIndices.size();
		}

		if (!core::Reserve(indices, indexTotal))
		{
			return false;
		}

		largestVertexCount = 0;

		for (size_t p = 0; p < model.m_Primitives.size(); ++p)
		{
			const MeshGeometry& mesh = model.m_Primitives[p].m_Mesh;
			largestVertexCount = std::max(largestVertexCount, mesh.m_Vertices.size());
			primitiveSlices[p].m_BaseVertex = static_cast<i32>(baseVertices[p]);
			primitiveSlices[p].m_FirstIndex = static_cast<u32>(indices.m_Count);
			primitiveSlices[p].m_IndexCount = static_cast<u32>(mesh.m_Indices.size());

			if (!AppendIndices(indices, mesh.m_Indices))
			{
				return false;
			}

			// Simplified levels (MeshOptimize.h) follow the full mesh in the shared index buffer and use the same vertices.
			const ModelPrimitive& source = model.m_Primitives[p];
			primitiveSlices[p].m_FirstLod = static_cast<u32>(viewer.m_LodRanges.m_Count);
			primitiveSlices[p].m_LodCount = static_cast<u32>(source.m_Lods.size());
			const u32 lodBase = static_cast<u32>(indices.m_Count);

			if (!AppendIndices(indices, source.m_LodIndices))
			{
				return false;
			}

			for (const MeshLOD& lod : source.m_Lods)
			{
				core::PushReserved
				(
					viewer.m_LodRanges,
					{
						.m_FirstIndex = lodBase + lod.m_FirstIndex,
						.m_IndexCount = lod.m_IndexCount,
						.m_Error = lod.m_Error,
					}
				);

				core::PushReserved(viewer.m_LodErrors, lod.m_Error);
			}
		}

		return true;
	}

	// Creates the model's four buffers; false when one is past the buffer size limit or fails to create.
	static bool CreateModelBuffers(render::ModelViewer& viewer, const ModelAsset& model, u64 vertexBytes, size_t indexCount)
	{
		render::Device& device = *viewer.m_Device;
		// A buffer size is a u32: a model past 4 GiB of vertices or indices is refused, not truncated.
		const u64 instanceBytes = static_cast<u64>(model.m_Instances.size()) * sizeof(DrawConstantsVertex);

		const u64 instanceIndexBytes =
			static_cast<u64>(model.m_Instances.size()) * INSTANCE_INDICES_PER_DRAW * INSTANCE_INDEX_STRIDE;
		const u64 indexBytesTotal = static_cast<u64>(indexCount) * IndexBytes(viewer.m_IndexType);

		const u64 largestBufferBytes = std::max({ vertexBytes, indexBytesTotal, instanceBytes, instanceIndexBytes });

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

		const bool hasVertices = !core::IsNullHandle(viewer.m_Vertices);
		const bool hasIndices = !core::IsNullHandle(viewer.m_Indices);
		const bool hasInstanceBuffer = !core::IsNullHandle(viewer.m_InstanceBuffer);
		const bool hasInstanceIndexBuffer = !core::IsNullHandle(viewer.m_InstanceIndexBuffer);

		return hasVertices && hasIndices && hasInstanceBuffer && hasInstanceIndexBuffer;
	}

	// Uploads the vertices, the indices and the default textures, and creates the model's image textures (into imageTextures).
	static bool UploadModelGeometryAndImages(
		render::ModelViewer& viewer,
		const ModelAsset& model,
		const core::Array<render::PackedVertex>& packedVertices,
		const core::Array<u32>& indices,
		jobs::JobSystem* jobs,
		const std::vector<render::PreparedModelImage>* prepared,
		core::Array<render::TextureHandle>& imageTextures,
		core::Allocator allocator
	)
	{
		render::Device& device = *viewer.m_Device;
		const std::vector<render::TextureRole> imageRoles = ClassifyModelImages(model);
		bool isUploaded = UploadToBuffer
		(
			device,
			viewer.m_Vertices,
			0,
			packedVertices.m_Items,
			static_cast<u32>(static_cast<u64>(packedVertices.m_Count) * sizeof(render::PackedVertex))
		);

		// the index bytes are scratch: they live on the call's allocator
		core::Array<u8> indexBytes(allocator);
		const bool isPacked = TryPackIndices(core::AsSpan(indices), viewer.m_IndexType, indexBytes);

		if (!isPacked)
		{
			CORE_LOG_ERROR("model viewer: indices do not fit 16 bits or the bytes cannot be allocated; mesh not uploaded");
		}

		isUploaded = isPacked &&
			UploadToBuffer(device, viewer.m_Indices, 0, indexBytes.m_Items, static_cast<u32>(indexBytes.m_Count)) &&
			isUploaded;
		// The default textures are uploaded again here (cheap) so they are on the GPU before the first draw.
		const u8 white[4] = { 255, 255, 255, 255 };
		const u8 flat[4] = { 128, 128, 255, 255 };
		isUploaded = UploadToTexture(device, viewer.m_DefaultWhite, white, 1, 1) && isUploaded;
		isUploaded = UploadToTexture(device, viewer.m_DefaultNormal, flat, 1, 1) && isUploaded;

		for (size_t i = 0; i < model.m_Images.size(); ++i)
		{
			const render::ModelImage& image = model.m_Images[i];

			if (!image.m_Rgba.empty())
			{
				const render::PreparedModelImage* const ready =
					prepared != nullptr && i < prepared->size() ? &(*prepared)[i] : nullptr;
				imageTextures[i] = CreateModelImageTexture
				(
					device,
					image,
					imageRoles[i],
					viewer.m_TextureCacheDirectory,
					viewer.m_IsTextureCompressionEnabled
						? QueryTextureCodecSupport(device.m_Capabilities)
														 : TextureCodecSupport{},
					{ .m_Quality = viewer.m_TextureQuality, .m_Jobs = jobs },
					ready
				);

				core::PushReserved(viewer.m_ModelTextures, imageTextures[i]);
			}
		}

		return isUploaded;
	}

	// Equal samplers of a file share one device sampler, the one of the first of them: a device holds render::MAX_SAMPLERS
	// and exporters often write one sampler per texture.
	static u32 FindFirstEqualSampler(const ModelAsset& model, u32 index)
	{
		const render::ModelSampler& sampler = model.m_Samplers[index];

		for (u32 first = 0; first < index; ++first)
		{
			const render::ModelSampler& other = model.m_Samplers[first];
			const bool isEqual = other.m_WrapU == sampler.m_WrapU && other.m_WrapV == sampler.m_WrapV &&
				other.m_MagFilter == sampler.m_MagFilter && other.m_MinFilter == sampler.m_MinFilter &&
				other.m_MipFilter == sampler.m_MipFilter && other.m_UsesMips == sampler.m_UsesMips;

			if (isEqual)
			{
				return first;
			}
		}

		return index;
	}

	// The sampler slot a material binds for the file's sampler `index`: the one equal samplers share, or `fallback` when
	// there is no such sampler or the device had no room for it.
	static u32 ResolveSamplerSlot(const render::ModelViewer& viewer, const ModelAsset& model, u32 index, u32 fallback)
	{
		if (index >= model.m_Samplers.size())
		{
			return fallback;
		}

		const u32 shared = FindFirstEqualSampler(model, index);
		const bool isMissing = core::IsNullHandle(viewer.m_Samplers[shared]);

		return isMissing ? fallback : shared;
	}

	// Textures that a slot does not fill read a neutral texture: flat for normal maps, white for everything else.
	static void FillMaterialTextures(
		const render::ModelViewer& viewer,
		const ModelAsset& model,
		const core::Array<render::TextureHandle>& imageTextures,
		u32 defaultSampler,
		render::ViewerMaterial& target,
		const ModelMaterial& source
	)
	{
		for (u32 slot = 0; slot < render::PBR_TEXTURE_SLOT_COUNT; ++slot)
		{
			const ModelTextureSlot& texture = PBRSlotOf(source, slot);
			const bool isNormal = slot == PBR_SLOT_NORMAL || slot == PBR_SLOT_CLEARCOAT_NORMAL;
			const bool hasValidImageIndex = texture.m_Image != NO_MODEL_INDEX && texture.m_Image < imageTextures.m_Count;
			bool hasImage = false;

			if (hasValidImageIndex)
			{
				hasImage = !core::IsNullHandle(imageTextures[texture.m_Image]);
			}

			const auto fallbackTexture = isNormal ? viewer.m_DefaultNormal : viewer.m_DefaultWhite;
			target.m_Textures[slot] = hasImage ? imageTextures[texture.m_Image] : fallbackTexture;
			target.m_Samplers[slot] = ResolveSamplerSlot(viewer, model, texture.m_Sampler, defaultSampler);
		}
	}

	// Creates the samplers and the viewer materials of the model; returns the index of the appended fallback material.
	static u32 BuildViewerMaterials(
		render::ModelViewer& viewer,
		const ModelAsset& model,
		const core::Array<render::TextureHandle>& imageTextures
	)
	{
		render::Device& device = *viewer.m_Device;

		// Samplers: one slot per glTF sampler of the file (empty where an equal one before it has the device sampler), then
		// the default (repeat, linear, mips) for textures without one. The default is made first, so a full device still has it.
		const render::SamplerHandle fallbackSampler = CreateViewerSampler(device, render::ModelSampler{});

		for (u32 i = 0; i < model.m_Samplers.size(); ++i)
		{
			render::SamplerHandle sampler{};

			if (FindFirstEqualSampler(model, i) == i)
			{
				sampler = CreateViewerSampler(device, model.m_Samplers[i]);
			}

			core::PushReserved(viewer.m_Samplers, sampler);
		}

		const u32 defaultSampler = static_cast<u32>(viewer.m_Samplers.m_Count);
		core::PushReserved(viewer.m_Samplers, fallbackSampler);

		for (const ModelMaterial& source : model.m_Materials)
		{
			render::ViewerMaterial material;
			material.m_Constants = PackPBRMaterial(source);
			FillMaterialTextures(viewer, model, imageTextures, defaultSampler, material, source);
			material.m_AlphaMode = source.m_AlphaMode;
			material.m_IsDoubleSided = source.m_IsDoubleSided;
			material.m_IsTransmissive = source.m_TransmissionFactor > 0.0f;
			core::PushReserved(viewer.m_Materials, material);
		}

		// The material for primitives that name none: a neutral dielectric, so a file without materials looks reasonable (the glTF
		// default, white and fully metallic and rough, would be harsh).
		ModelMaterial neutral;
		neutral.m_Name = "default";
		neutral.m_BaseColor[0] = neutral.m_BaseColor[1] = neutral.m_BaseColor[2] = 0.8f;
		neutral.m_Metallic = 0.0f;
		neutral.m_Roughness = 0.5f;
		render::ViewerMaterial fallback;
		fallback.m_Constants = PackPBRMaterial(neutral);
		FillMaterialTextures(viewer, model, imageTextures, defaultSampler, fallback, neutral);
		const u32 fallbackIndex = static_cast<u32>(viewer.m_Materials.m_Count);
		core::PushReserved(viewer.m_Materials, fallback);

		return fallbackIndex;
	}

	// One draw per model instance, from its primitive's slice.
	void BuildViewerDraws(
		render::ModelViewer& viewer,
		const ModelAsset& model,
		const core::Array<render::ViewerDraw>& primitiveSlices,
		u32 fallbackIndex
	)
	{
		for (const ModelInstance& instance : model.m_Instances)
		{
			// a hand-built model may name a primitive it lacks: skip that instance instead of reading past the arrays
			if (instance.m_Primitive >= primitiveSlices.m_Count)
			{
				CORE_LOG_ERROR
				(
					"render: a model instance names primitive %u of %u; skipped",
					instance.m_Primitive,
					static_cast<u32>(primitiveSlices.m_Count)
				);

				continue;
			}

			render::ViewerDraw draw = primitiveSlices[instance.m_Primitive];
			const u32 materialIndex = instance.m_Material != NO_MODEL_INDEX
				? instance.m_Material
				: model.m_Primitives[instance.m_Primitive].m_Material;
			draw.m_Material = materialIndex != NO_MODEL_INDEX && materialIndex < fallbackIndex
				? materialIndex
				: fallbackIndex;
			draw.m_WorldFromLocal = instance.m_WorldFromLocal;
			draw.m_WorldScale = core::MaxAxisScale(instance.m_WorldFromLocal);
			draw.m_LocalCenter = model.m_Primitives[instance.m_Primitive].m_Mesh.m_BoundingSphere.m_Center;
			draw.m_LocalRadius = model.m_Primitives[instance.m_Primitive].m_Mesh.m_BoundingSphere.m_Radius;
			draw.m_WorldCenter = core::TransformPoint(instance.m_WorldFromLocal, draw.m_LocalCenter);

			ComputeNormalRows(instance.m_WorldFromLocal, draw.m_NormalRows);
			core::PushReserved(viewer.m_Draws, draw);
		}
	}

	// Removes the replaced model's lights and adds the new model's.
	static void ReplaceModelLights(render::ModelViewer& viewer, const LoadedModel& oldModel, const ModelAsset& model)
	{
		// Newest first: the table hands out the slot freed last, so the new model's first light gets the first slot and casts
		// the shadow (PackLights), also when this model was shown before.
		for (size_t i = oldModel.m_ModelLights.m_Count; i-- > 0;)
		{
			RemoveLight(viewer.m_Lights, oldModel.m_ModelLights[i]);
		}

		for (const render::LightRecord& light : model.m_Lights)
		{
			const render::LightHandle handle = AddLight(viewer.m_Lights, light);

			if (!core::IsNullHandle(handle))
			{
				core::PushReserved(viewer.m_ModelLights, handle);
			}
		}
	}

	// A viewer that was destroyed has no device; a model without instances has nothing to show.
	static bool CanReplaceModel(const render::ModelViewer& viewer, const ModelAsset& model)
	{
		const bool isModelEmpty = model.m_Instances.empty();

		return viewer.m_Device != nullptr && !isModelEmpty;
	}

	bool ViewerSetModel(
		render::ModelViewer& viewer,
		const ModelAsset& model,
		jobs::JobSystem* jobs,
		const std::vector<render::PreparedModelImage>* prepared,
		core::Allocator allocator
	)
	{
		PROFILE_ZONE("render::ViewerSetModel");

		if (!CanReplaceModel(viewer, model))
		{
			return false;
		}

		render::Device& device = *viewer.m_Device;
		LoadedModel oldModel = MoveModel(viewer);
		const auto fail = [&]()
		{
			ReleaseModel(viewer);
			RestoreModel(viewer, std::move(oldModel));

			return false;
		};

		// One index buffer and one vertex buffer for all primitives; each primitive remembers its first index and vertex.
		core::Array<render::PackedVertex> packedVertices(allocator);
		core::Array<u32> baseVertices(allocator);

		if (!PackModelVertices(model, packedVertices, baseVertices))
		{
			return fail();
		}

		// The UVs are stored as half floats; say so when a widely tiled model would show it.
		const f32 uvErrorTexels = WorstHalfUVErrorInTexels(model);

		if (uvErrorTexels > render::HALF_UV_WARNING_TEXELS)
		{
			CORE_LOG_WARNING("render: half-float UVs are off by up to %.2f texels", static_cast<f64>(uvErrorTexels));
		}

		// The build-time buffers live on the call's allocator, the viewer's own arrays on the viewer's.
		core::Array<u32> indices(allocator);
		core::Array<render::ViewerDraw> primitiveSlices(allocator);
		core::Array<render::TextureHandle> imageTextures(allocator);

		const bool hasSlices = core::SetCount(primitiveSlices, model.m_Primitives.size());
		const bool hasTextures = core::SetCount(imageTextures, model.m_Images.size());

		if (!hasSlices || !hasTextures)
		{
			return fail();
		}

		if (!ReserveModelRecords(viewer, model))
		{
			return fail();
		}

		// Indices count from their primitive's first vertex: the largest primitive decides the whole buffer's type.
		size_t largestVertexCount = 0;

		if (!BuildModelIndices(viewer, model, baseVertices, indices, primitiveSlices, largestVertexCount))
		{
			return fail();
		}

		viewer.m_IndexType = ChooseIndexType(largestVertexCount);
		const u64 vertexBytes = static_cast<u64>(packedVertices.m_Count) * sizeof(render::PackedVertex);

		if (!CreateModelBuffers(viewer, model, vertexBytes, static_cast<size_t>(indices.m_Count)))
		{
			return fail();
		}

		if (!BeginFrame(device))
		{
			return fail();
		}

		bool isUploaded =
			UploadModelGeometryAndImages(viewer, model, packedVertices, indices, jobs, prepared, imageTextures, allocator);

		const u32 fallbackIndex = BuildViewerMaterials(viewer, model, imageTextures);
		BuildViewerDraws(viewer, model, primitiveSlices, fallbackIndex);
		isUploaded = UploadInstanceRows(device, viewer.m_InstanceBuffer, core::AsSpan(viewer.m_Draws)) && isUploaded;
		viewer.m_IsInstanceBufferDirty = false;
		const bool isSubmitted = render::EndFrame(device, {}, nullptr);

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
		EnsureBehindGlassResources(viewer, allocator);

		return true;
	}

	bool ViewerSetEnvironment(render::ModelViewer& viewer, const BakedIBL& ibl)
	{
		PROFILE_ZONE("render::ViewerSetEnvironment");

		// a viewer that was destroyed has no device
		if (viewer.m_Device == nullptr)
		{
			return false;
		}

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

	bool LoadViewerLightingText(ModelViewer& viewer, ShaderFileReader read)
	{
		if (!viewer.m_PBRLightingText.empty())
		{
			return true;
		}

		std::vector<u8> bytes;

		if (!read(viewer.m_ShaderDirectory.c_str(), "PBRLighting.hlsli", bytes))
		{
			return false;
		}

		viewer.m_PBRLightingText.assign(bytes.begin(), bytes.end());

		return true;
	}

	void ViewerSetGraphMaterial(
		render::ModelViewer& viewer,
		material::ShaderService& service,
		u64 key,
		const std::string& materialHlsl,
		const std::vector<material::Vec4>& params,
		const std::vector<material::ParameterPlace>& parameterPlaces,
		render::AlphaMode alphaMode
	)
	{
		if (viewer.m_Device == nullptr)
		{
			SetMaterialCompileFailure(viewer.m_GraphCompile, "viewer has no render device");

			return;
		}

		if (!TakesGeneratedShaders(*viewer.m_Device))
		{
			SetMaterialCompileFailure(viewer.m_GraphCompile, "the device takes neither SPIR-V nor DXIL shaders");

			return;
		}

		// every edit of the material graph comes through here: the file is read once per viewer
		if (!LoadViewerLightingText(viewer, ReadShaderBlob))
		{
			SetMaterialCompileFailure(viewer.m_GraphCompile, "PBRLighting.hlsli not found in the shader directory");

			return;
		}

		const std::string& lighting = viewer.m_PBRLightingText;

		// The frame constants of the viewer take fragment slot 1 here: slot 0 belongs to the generated MaterialParams block.
		viewer.m_GraphSubmitAlphaMode = alphaMode;
		const std::string text = "#define PRISMLAB_PBR_FRAME_REGISTER b1\n#define PRISMLAB_PBR_FRAME_BINDING 1\n" +
			std::string(SurfaceAlphaDefine(alphaMode)) + lighting + MaterialTextureDeclarations() + materialHlsl +
			GRAPH_MATERIAL_WRAPPER_HLSL;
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

	void ViewerUseGraphMaterial(render::ModelViewer& viewer, bool use)
	{
		viewer.m_UsesGraphMaterial = use;
	}

	void ViewerForgetGraphMaterial(render::ModelViewer& viewer)
	{
		viewer.m_GraphCompile = {}; // with the hashes of what was built: the same shader is built again when it comes back

		if (viewer.m_Device == nullptr)
		{
			return;
		}

		// before the set's fragment shader
		DestroyGraphicsPipeline(*viewer.m_Device, viewer.m_GraphPipelineMirrored);
		DestroyGraphicsPipeline(*viewer.m_Device, viewer.m_GraphPipelineDoubleSided);
		DestroyGraphMaterialPipelines(*viewer.m_Device, viewer.m_GraphPipelines);
		viewer.m_GraphPipelineMirrored = {};
		viewer.m_GraphPipelineDoubleSided = {};
		viewer.m_GraphPipelines = {};
	}

	void ViewerClearGraphTexture(render::ModelViewer& viewer, u32 slot)
	{
		if (viewer.m_Device == nullptr || slot >= render::MATERIAL_TEXTURE_SLOT_COUNT)
		{
			return;
		}

		++viewer.m_ContentRevision;
		DestroyTexture(*viewer.m_Device, viewer.m_GraphTextures[slot]);
		viewer.m_GraphTextures[slot] = render::TextureHandle{};
	}

	bool ViewerSetGraphTexture(render::ModelViewer& viewer, u32 slot, const u8* rgba, u32 width, u32 height, bool isSrgb)
	{
		if (rgba == nullptr)
		{
			return false;
		}

		render::ModelImage image =
		{
			.m_Width = width,
			.m_Height = height,
			.m_IsSrgb = isSrgb,
		};

		const size_t byteCount = static_cast<size_t>(width) * height * 4;
		image.m_Rgba.assign(rgba, rgba + byteCount);

		return ViewerSetGraphTexture(viewer, slot, image);
	}

	bool ViewerSetGraphTexture(
		render::ModelViewer& viewer,
		u32 slot,
		const render::ModelImage& image,
		jobs::JobSystem* jobs,
		const render::PreparedModelImage* prepared
	)
	{
		const bool hasPixels = !image.m_Rgba.empty();

		if (viewer.m_Device == nullptr || !hasPixels || slot >= render::MATERIAL_TEXTURE_SLOT_COUNT)
		{
			return false;
		}

		render::Device& device = *viewer.m_Device;
		const render::TextureCodecSupport uncompressed{};
		const render::CompressOptions options = { .m_Jobs = jobs };
		const render::TextureRole role = GraphImageRole(image);
		render::PreparedModelImage made;

		if (prepared == nullptr)
		{
			made = PrepareGraphImage(image, options);
			prepared = &made;
		}

		// Without memory for the levels in the background there is none here either: the slot stays as it is.
		if (prepared->m_MipChain.m_Levels.empty())
		{
			return false;
		}

		// The slot keeps its previous texture until the new one is uploaded.
		if (!BeginFrame(device))
		{
			return false;
		}

		const render::TextureHandle texture =
			CreateModelImageTexture(device, image, role, std::string(), uncompressed, options, prepared);

		const bool isEnded = render::EndFrame(device, {}, nullptr);
		const bool isCreated = !core::IsNullHandle(texture);

		if (!isCreated || !isEnded)
		{
			DestroyTexture(device, texture);

			return false;
		}

		++viewer.m_ContentRevision;
		DestroyTexture(device, viewer.m_GraphTextures[slot]);
		viewer.m_GraphTextures[slot] = texture;

		return true;
	}

	MaterialProgramState ViewerPollGraphMaterial(render::ModelViewer& viewer)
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

		// a viewer that was destroyed has no device: nothing to build with
		if (viewer.m_Device == nullptr)
		{
			return viewer.m_GraphCompile.m_State;
		}

		render::Device& device = *viewer.m_Device;
		// Built beside the set in use, which stays until every new object exists (SwapGraphMaterialPipelines).
		render::GraphMaterialPipelines candidate;
		candidate.m_BlobHash = result.m_Hash;
		candidate.m_AlphaMode = viewer.m_GraphSubmitAlphaMode;
		// The blob is already for this device backend, so it goes into both slots; CreateShader picks one.
		candidate.m_FragmentShader = CreateShader
		(
			device,
			{ .m_DebugName = "PSGraph",
			  .m_Stage = render::ShaderStage::FRAGMENT,
			  .m_EntryPoint = "PSGraph",
			  .m_Spirv = result.m_Blob.data(),
			  .m_SpirvSize = static_cast<u32>(result.m_Blob.size()),
			  .m_Dxil = result.m_Blob.data(),
			  .m_DxilSize = static_cast<u32>(result.m_Blob.size()),
			  .m_UniformBufferCount = 2,
			  .m_SamplerCount = render::VIEWER_TEXTURE_SLOT_COUNT }
		);

		render::GraphicsPipelineDesc model;
		model.m_DebugName = "pbr graph";
		model.m_ColorFormat = viewer.m_HdrFormat;
		model.m_DepthFormat = render::ChooseSceneDepthFormat(device.m_Capabilities);
		model.m_VertexShader = viewer.m_ModelVertexShader;
		model.m_FragmentShader = candidate.m_FragmentShader;
		// Depth stays written when blended, as in the transmission pipelines: inside one mesh the far triangles must not paint
		// over the near ones. The model's own blended materials write none.
		model.m_IsBlendEnabled = candidate.m_AlphaMode == AlphaMode::BLEND;
		FillModelVertexLayout(model);
		render::GraphicsPipelineHandle mirrored;
		render::GraphicsPipelineHandle doubleSided;

		if (!core::IsNullHandle(candidate.m_FragmentShader))
		{
			candidate.m_Pipeline = CreateGraphicsPipeline(device, model);
			model.m_IsFrontFaceClockwise = true;
			mirrored = CreateGraphicsPipeline(device, model);
			model.m_IsFrontFaceClockwise = false;
			model.m_IsBackFaceCullingEnabled = false;
			doubleSided = CreateGraphicsPipeline(device, model);
		}

		const bool isMirroredNull = core::IsNullHandle(mirrored);
		const bool isDoubleSidedNull = core::IsNullHandle(doubleSided);

		// These two belong to the set: without them the candidate counts as incomplete and the previous set stays.
		if (isMirroredNull || isDoubleSidedNull)
		{
			DestroyGraphicsPipeline(device, candidate.m_Pipeline);
			candidate.m_Pipeline = {};
		}

		render::GraphMaterialPipelines retired;
		const bool isSwapped = SwapGraphMaterialPipelines(viewer.m_GraphPipelines, candidate, retired);

		if (isSwapped)
		{
			std::swap(viewer.m_GraphPipelineMirrored, mirrored);
			std::swap(viewer.m_GraphPipelineDoubleSided, doubleSided);
		}

		// the replaced ones, or the candidate's
		DestroyGraphicsPipeline(device, mirrored);
		DestroyGraphicsPipeline(device, doubleSided);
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

	render::LightHandle ViewerAddLight(render::ModelViewer& viewer, const render::LightRecord& light)
	{
		return AddLight(viewer.m_Lights, light);
	}

	// Removes every entry equal to `handle` from the array, keeping the order of the others.
	static void EraseLightHandle(core::Array<render::LightHandle>& handles, render::LightHandle handle)
	{
		u64 keptCount = 0;

		for (u64 i = 0; i < handles.m_Count; ++i)
		{
			if (handles[i] == handle)
			{
				continue;
			}

			handles[keptCount] = handles[i];
			++keptCount;
		}

		handles.m_Count = keptCount;
	}

	bool ViewerRemoveLight(render::ModelViewer& viewer, render::LightHandle handle)
	{
		EraseLightHandle(viewer.m_ModelLights, handle);

		return RemoveLight(viewer.m_Lights, handle);
	}

	void ViewerClearLights(render::ModelViewer& viewer)
	{
		ClearLights(viewer.m_Lights);
		core::Clear(viewer.m_ModelLights);
	}

	void ViewerSetModelLightsEnabled(render::ModelViewer& viewer, bool isEnabled)
	{
		for (const render::LightHandle handle : viewer.m_ModelLights)
		{
			if (render::LightRecord* light = render::FindLight(viewer.m_Lights, handle))
			{
				light->m_IsEnabled = isEnabled;
			}
		}
	}

	bool ViewerSetShadowSettings(render::ModelViewer& viewer, const ShadowSettings& settings)
	{
		ShadowSettings clamped = settings;
		clamped.m_PcfRadius = std::min(clamped.m_PcfRadius, MAX_SHADOW_PCF_RADIUS);
		clamped.m_Resolution = std::clamp(clamped.m_Resolution, MIN_VIEWER_SHADOW_RESOLUTION, MAX_VIEWER_SHADOW_RESOLUTION);

		if (clamped.m_Resolution != viewer.m_Shadow.m_Resolution)
		{
			// a viewer that was destroyed has no device to make the new shadow map on
			if (viewer.m_Device == nullptr)
			{
				return false;
			}

			render::Device& device = *viewer.m_Device;
			const render::TextureHandle resized = CreateTexture
			(
				device,
				{
					.m_DebugName = "ViewerShadowMap",
					.m_Width = clamped.m_Resolution,
					.m_Height = clamped.m_Resolution,
					.m_Format = render::TextureFormat::D16,
					.m_IsSampledDepth = true,
				}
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

	MaterialProgramState ViewerWaitGraphMaterial(render::ModelViewer& viewer)
	{
		if (viewer.m_GraphCompile.m_Service != nullptr)
		{
			material::WaitIdle(*viewer.m_GraphCompile.m_Service);
		}

		return ViewerPollGraphMaterial(viewer);
	}

	void ViewerSetBloom(render::ModelViewer& viewer, const render::ViewerBloomSettings& settings)
	{
		render::ViewerBloomSettings clamped = settings;
		clamped.m_Threshold = std::clamp(clamped.m_Threshold, 0.0f, BLOOM_MAX_THRESHOLD);
		clamped.m_Knee = std::clamp(clamped.m_Knee, BLOOM_MIN_KNEE, BLOOM_MAX_KNEE);
		clamped.m_Intensity = std::clamp(clamped.m_Intensity, 0.0f, BLOOM_MAX_INTENSITY);
		clamped.m_Scatter = std::clamp(clamped.m_Scatter, 0.0f, 1.0f);
		clamped.m_LevelCount = std::clamp(clamped.m_LevelCount, 1u, render::VIEWER_MAX_BLOOM_LEVELS);
		viewer.m_Bloom = clamped;
	}

	u32 ViewerBloomLevelCount(u32 width, u32 height, u32 requested)
	{
		const u32 shortEdge = std::min(width, height);
		const u32 maxLevelCount = std::min(requested, render::VIEWER_MAX_BLOOM_LEVELS);
		u32 count = 0;

		// Level i has a short side of shortEdge >> (i + 1) texels.
		while (count < maxLevelCount && (shortEdge >> (count + 1)) >= BLOOM_MIN_LEVEL_EDGE)
		{
			++count;
		}

		return count;
	}

	ViewerCamera ClampViewerCamera(const ViewerCamera& view)
	{
		// a value that is not a number fails every comparison, so std::clamp would hand it back unchanged
		const auto clampOrDefault = [](f32 value, f32 lowest, f32 highest, f32 fallback)
		{
			return std::isnan(value) ? fallback : std::clamp(value, lowest, highest);
		};

		const ViewerCamera defaults;
		ViewerCamera clamped = view;
		clamped.m_Yaw = std::isfinite(view.m_Yaw) ? view.m_Yaw : defaults.m_Yaw;
		clamped.m_Pitch = clampOrDefault(view.m_Pitch, -CAMERA_ELEVATION_LIMIT, CAMERA_ELEVATION_LIMIT, defaults.m_Pitch);

		clamped.m_DistanceScale = clampOrDefault
		(
			view.m_DistanceScale,
			VIEWER_ACCEPTED_MIN_DISTANCE_SCALE,
			VIEWER_ACCEPTED_MAX_DISTANCE_SCALE,
			defaults.m_DistanceScale
		);

		clamped.m_FieldOfView = clampOrDefault
		(
			view.m_FieldOfView,
			VIEWER_ACCEPTED_MIN_FIELD_OF_VIEW,
			VIEWER_ACCEPTED_MAX_FIELD_OF_VIEW,
			defaults.m_FieldOfView
		);

		return clamped;
	}

	u64 HashViewerPicture(const render::ModelViewer& viewer, const render::ViewerCamera& requestedView)
	{
		const ViewerCamera view = ClampViewerCamera(requestedView); // the picture is rendered from the clamped camera

		// ModelViewer.h lists the inputs; an input added to ViewerRender is added there and here.
		const auto handleNumber = [](auto handle)
		{
			return (static_cast<u64>(handle.m_Index) << 32) | handle.m_Generation;
		};

		const bool hasGraphPipelines = IsComplete(viewer.m_GraphPipelines);
		const bool usesGraphMaterial = viewer.m_UsesGraphMaterial && hasGraphPipelines;

		const u64 numbers[] =
		{
			viewer.m_Width,
			viewer.m_Height,
			viewer.m_ContentRevision,
			viewer.m_Draws.m_Count,
			viewer.m_UsesLods,
			std::bit_cast<u32>(viewer.m_LodMaxErrorPixels),
			usesGraphMaterial,
			viewer.m_GraphPipelines.m_BlobHash,
			handleNumber(viewer.m_GraphPipelines.m_Pipeline),
			handleNumber(viewer.m_GraphPipelineMirrored),
			handleNumber(viewer.m_GraphPipelineDoubleSided),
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

		for (const render::TextureHandle texture : viewer.m_GraphTextures)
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
		render::ShaderLights lights;
		render::PackLights(viewer.m_Lights, lights);
		const u64 lightCount[] = { lights.m_Count };
		hash = core::HashBytes64(lightCount, sizeof lightCount, hash);

		return core::HashBytes64(lights.m_Lights, sizeof lights.m_Lights, hash);
	}

} // namespace render

namespace
{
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
	// ExecuteFrameGraph, before ViewerRender returns. The textures and names must stay here, not in the block that adds the passes
	// that use them (a Release-only crash otherwise: Debug keeps the dead stack slots intact).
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

	// Smallest radius the camera is fitted to: a model without a size still gets a finite view.
	constexpr f32 MIN_FIT_RADIUS = 1e-6f;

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
	void BindAlphaTestMaterial(ViewerFrame& frame, const render::ViewerMaterial& material)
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
	void RecordShadowPass(ViewerFrame& frame)
	{
		render::Device& device = frame.m_Device;
		const render::ModelViewer& viewer = frame.m_Viewer;
		BindIndexBuffer(device, viewer.m_Indices, viewer.m_IndexType);
		BindModelVertexStreams(device, viewer);
		ViewConstantsVertex shadowView = {};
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
	void AddShadowPass(ViewerFrame& frame)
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

	render::GraphMaterialUse GetGraphMaterialUse(const render::ModelViewer& viewer, bool usesGraphMaterial)
	{
		if (!usesGraphMaterial)
		{
			return render::GraphMaterialUse::NONE;
		}

		const bool isBlended = viewer.m_GraphPipelines.m_AlphaMode == render::AlphaMode::BLEND;

		return isBlended ? render::GraphMaterialUse::BLENDED : render::GraphMaterialUse::OPAQUE_SURFACE;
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

	// The shadow map alone needs a sampler of the viewer; the other slots keep what `samplers` holds.
	void FillEnvironmentBindings(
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

	// What a camera pass records its batches with: the pass kind, its three pipelines and, for a graph material, the textures
	// every draw samples.
	struct CameraPassState
	{
		DrawPass m_DrawPass = DrawPass::OPAQUE_PASS;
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
	render::GraphicsPipelineHandle PickPassPipeline(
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
	void ChoosePassPipelines(const render::ModelViewer& viewer, bool isGraphDraw, DrawPass drawPass, CameraPassState& state)
	{
		state.m_DrawPass = drawPass;
		state.m_IsBlendPass = drawPass != DrawPass::OPAQUE_PASS;
		state.m_IsTransmissionPass = drawPass == DrawPass::TRANSMISSION;
		state.m_IsBehindGlassPass = drawPass == DrawPass::BLEND_BEHIND_GLASS;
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

		if (state.m_IsBehindGlassPass || drawPass == DrawPass::GLASS_DEPTH)
		{
			// A graph material replaces the glass too, so these passes never draw one.
			CORE_ASSERT(!isGraphDraw);
			state.m_SingleSided = state.m_IsBehindGlassPass ? viewer.m_BehindGlassPipeline : viewer.m_GlassDepthPipeline;
			state.m_Mirrored = state.m_SingleSided;
			state.m_DoubleSided = state.m_SingleSided;
		}

		const bool hasMaskedPipelines = drawPass == DrawPass::OPAQUE_PASS && !isGraphDraw;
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
	void BeginCameraPass(ViewerFrame& frame, DrawPass drawPass, render::TextureHandle sceneTexture, CameraPassState& state)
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
	render::GraphicsPipelineHandle WantedPipeline(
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
	void PushPipelineBindData(ViewerFrame& frame, const CameraPassState& state, render::ViewerPipelineVariant variant)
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
	void BindModelMaterial(ViewerFrame& frame, const CameraPassState& state, const render::ViewerMaterial& material)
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

	// Records the batches of a camera pass: model materials (constants, PBR_TEXTURE_SLOT_COUNT textures with their own samplers) or the graph
	// material. The camera goes in once per pass (the background's push serves the opaque draws), the frame data once per
	// pipeline bind, a model material only when a batch has another one than the batch before, the graph material's
	// textures once; the instance transforms come from the instance buffer, bound once. Pushes and bindings last until the
	// render pass ends (Device.h), also across a pipeline change, so what a batch skips is still in place.
	void RecordCameraPass(
		ViewerFrame& frame,
		const std::vector<render::ViewerDrawBatch>& batches,
		DrawPass drawPass,
		render::TextureHandle sceneTexture = {}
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

				if (drawPass == DrawPass::GLASS_DEPTH)
				{
					BindAlphaTestMaterial(frame, material);
				}
				else
				{
					BindModelMaterial(frame, state, material);
				}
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

	// The environment as the background: one triangle over the whole target, no depth.
	void RecordBackground(ViewerFrame& frame)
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
	void DeclareViewerPass(ViewerFrame& frame, render::FrameGraphPassBuilder& builder)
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

	// A fullscreen draw of a pass that blurs and packs the opaque scene: pipeline, constants (the first texture's texel size
	// in m_Texel) and its textures, all with the post sampler.
	void RecordSceneCopy(
		ViewerFrame& frame,
		render::GraphicsPipelineHandle pipeline,
		ViewerPostConstants constants,
		u32 sourceWidth,
		u32 sourceHeight,
		const render::TextureHandle (&textures)[SCENE_ATLAS_SAMPLER_COUNT],
		u32 textureCount
	)
	{
		constants.m_Texel[0] = 1.0f / static_cast<f32>(sourceWidth);
		constants.m_Texel[1] = 1.0f / static_cast<f32>(sourceHeight);
		render::SamplerHandle samplers[SCENE_ATLAS_SAMPLER_COUNT];

		for (render::SamplerHandle& sampler : samplers)
		{
			sampler = frame.m_Viewer.m_PostSampler;
		}

		render::BindGraphicsPipeline(frame.m_Device, pipeline);
		PushFragmentConstants(frame.m_Device, frame.m_Cost, 0, &constants, sizeof constants);
		BindFragmentTextures(frame.m_Device, 0, textures, samplers, textureCount);
		Draw(frame.m_Device, 3, 1, 0, 0);
		++frame.m_Cost.m_PostPasses;
		++frame.m_Cost.m_TrianglesSubmitted;
	}

	// Declares a scene chain level: it samples the level before and creates its own texture.
	void DeclareSceneDown(ViewerFrame& frame, render::FrameGraphPassBuilder& builder, u32 level)
	{
		CORE_ASSERT(level >= 1 && level < render::SCENE_COLOR_MAX_LEVELS);
		const render::ModelViewer& viewer = frame.m_Viewer;
		SampleTexture(builder, level == 1 ? frame.m_SceneBehindGlass : frame.m_SceneLevels[level - 1]);
		std::snprintf(frame.m_SceneNames[level], sizeof frame.m_SceneNames[level], "ViewerSceneLevel%u", level);

		frame.m_SceneLevels[level] = CreateTransientTexture
		(
			builder,
			{
				.m_DebugName = frame.m_SceneNames[level],
				.m_Width = render::SceneColorLevelExtent(viewer.m_Width, level),
				.m_Height = render::SceneColorLevelExtent(viewer.m_Height, level),
				.m_Format = viewer.m_HdrFormat,
			}
		);

		WriteColorAttachment(builder, frame.m_SceneLevels[level], {});
	}

	// Records a scene chain level: a 13-tap downsample of the level before.
	void RecordSceneDown(ViewerFrame& frame, const render::FrameGraphPassContext& context, u32 level)
	{
		const render::ModelViewer& viewer = frame.m_Viewer;
		render::TextureHandle textures[SCENE_ATLAS_SAMPLER_COUNT] = {};
		textures[0] =
			render::ResolveGraphTexture(context, level == 1 ? frame.m_SceneBehindGlass : frame.m_SceneLevels[level - 1]);

		RecordSceneCopy
		(
			frame,
			viewer.m_SceneDownPipeline,
			ViewerPostConstants{},
			render::SceneColorLevelExtent(viewer.m_Width, level - 1),
			render::SceneColorLevelExtent(viewer.m_Height, level - 1),
			textures,
			1
		);
	}

	// Declares the atlas pass: it samples the scene and every chain level and creates the atlas texture.
	void DeclareSceneAtlas(ViewerFrame& frame, render::FrameGraphPassBuilder& builder)
	{
		const render::ModelViewer& viewer = frame.m_Viewer;
		SampleTexture(builder, frame.m_SceneBehindGlass);

		for (u32 level = 1; level < frame.m_SceneLevelCount; ++level)
		{
			SampleTexture(builder, frame.m_SceneLevels[level]);
		}

		frame.m_SceneAtlas = CreateTransientTexture
		(
			builder,
			{
				.m_DebugName = "ViewerSceneAtlas",
				.m_Width = render::SceneColorAtlasWidth(viewer.m_Width),
				.m_Height = viewer.m_Height,
				.m_Format = viewer.m_HdrFormat,
			}
		);

		WriteColorAttachment(builder, frame.m_SceneAtlas, {});
	}

	// Records the atlas pass: the scene and its chain levels packed into one texture.
	void RecordSceneAtlas(ViewerFrame& frame, const render::FrameGraphPassContext& context)
	{
		const render::ModelViewer& viewer = frame.m_Viewer;
		// A slot of a level this picture has no use for reads the scene again: every slot must hold a texture.
		const render::TextureHandle scene = render::ResolveGraphTexture(context, frame.m_SceneBehindGlass);
		render::TextureHandle textures[SCENE_ATLAS_SAMPLER_COUNT];

		for (u32 slot = 0; slot < SCENE_ATLAS_SAMPLER_COUNT; ++slot)
		{
			textures[slot] = scene;
		}

		for (u32 level = 1; level < frame.m_SceneLevelCount; ++level)
		{
			textures[SCENE_ATLAS_FIRST_LEVEL_SLOT + level - 1] =
				render::ResolveGraphTexture(context, frame.m_SceneLevels[level]);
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

	// Records the copy of the opaque scene: the atlas pass with no level but the scene itself.
	void RecordSceneBehindGlass(ViewerFrame& frame, const render::FrameGraphPassContext& context)
	{
		const render::ModelViewer& viewer = frame.m_Viewer;
		render::TextureHandle textures[SCENE_ATLAS_SAMPLER_COUNT];

		for (render::TextureHandle& texture : textures)
		{
			texture = render::ResolveGraphTexture(context, frame.m_HdrColor);
		}

		ViewerPostConstants constants = {};
		constants.m_Threshold[0] = static_cast<f32>(viewer.m_Width);
		constants.m_Threshold[1] = static_cast<f32>(viewer.m_Height);
		constants.m_Threshold[2] = 1.0f;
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

	// The pass that fills frame.m_GlassDepth.
	void AddGlassDepthPass(ViewerFrame& frame)
	{
		AddPass
		(
			frame.m_Graph,
			"GlassDepth",
			[&frame](render::FrameGraphPassBuilder& builder)
			{
				frame.m_GlassDepth = CreateTransientTexture
				(
					builder,
					{
						.m_DebugName = "ViewerGlassDepth",
						.m_Width = frame.m_Viewer.m_Width,
						.m_Height = frame.m_Viewer.m_Height,
						.m_Format = render::ChooseSceneDepthFormat(frame.m_Device.m_Capabilities),
					}
				);

				render::FrameGraphAttachmentDesc cleared = { .m_HasClear = true };
				cleared.m_ClearValue.m_Value[0] = 1.0f;
				render::WriteDepthAttachment(builder, frame.m_GlassDepth, cleared);
			},
			[&frame](const render::FrameGraphPassContext&)
			{
				// what remains is the nearest glass of every pixel
				RecordCameraPass(frame, frame.m_DrawLists.m_TransmissionBatches, DrawPass::GLASS_DEPTH);
			}
		);
	}

	// Glass hides a blended surface behind it from the transparent pass, so what it refracts must hold that surface: a copy of the
	// opaque scene, then the blended surfaces, tested against the opaque depth and, per pixel, kept only behind the nearest
	// glass (the depth of a pass of its own). A surface in front of the glass is drawn over it later, so it must not be here.
	void AddSceneBehindGlassPasses(ViewerFrame& frame)
	{
		AddGlassDepthPass(frame);
		AddPass
		(
			frame.m_Graph,
			"SceneBehindGlass",
			[&frame](render::FrameGraphPassBuilder& builder)
			{
				const render::ModelViewer& viewer = frame.m_Viewer;
				SampleTexture(builder, frame.m_HdrColor);
				frame.m_SceneBehindGlass = CreateTransientTexture
				(
					builder,
					{
						.m_DebugName = "ViewerSceneBehindGlass",
						.m_Width = viewer.m_Width,
						.m_Height = viewer.m_Height,
						.m_Format = viewer.m_HdrFormat,
					}
				);

				WriteColorAttachment(builder, frame.m_SceneBehindGlass, {});
			},
			[&frame](const render::FrameGraphPassContext& context)
			{
				RecordSceneBehindGlass(frame, context);
			}
		);

		AddPass
		(
			frame.m_Graph,
			"BlendedBehindGlass",
			[&frame](render::FrameGraphPassBuilder& builder)
			{
				if (frame.m_HasShadow)
				{
					SampleTexture(builder, frame.m_ShadowTexture);
				}

				SampleTexture(builder, frame.m_GlassDepth);
				const render::FrameGraphAttachmentDesc kept = { .m_KeepsContents = true };
				WriteColorAttachment(builder, frame.m_SceneBehindGlass, kept);
				render::WriteDepthAttachment(builder, frame.m_ViewerDepth, kept);
			},
			[&frame](const render::FrameGraphPassContext& context)
			{
				RecordCameraPass
				(
					frame,
					frame.m_DrawLists.m_BlendBatchesBehindGlass,
					DrawPass::BLEND_BEHIND_GLASS,
					render::ResolveGraphTexture(context, frame.m_GlassDepth)
				);
			}
		);
	}

	// The passes that blur the scene behind the glass and pack it into the atlas, then the transmission pass: same colour and
	// depth attachments, loaded; the surfaces refract the atlas.
	void AddTransmissionPasses(ViewerFrame& frame)
	{
		CORE_ASSERT(frame.m_SceneLevelCount <= render::SCENE_COLOR_MAX_LEVELS);
		frame.m_SceneBehindGlass = frame.m_HdrColor;

		const bool hasBlendedBehindGlass = !frame.m_DrawLists.m_BlendBatchesBehindGlass.empty();
		const bool canDrawBehindGlass = render::HasBehindGlassResources(frame.m_Viewer);

		if (hasBlendedBehindGlass && canDrawBehindGlass)
		{
			AddSceneBehindGlassPasses(frame);
		}

		for (u32 level = 1; level < frame.m_SceneLevelCount; ++level)
		{
			AddPass
			(
				frame.m_Graph,
				"SceneDown",
				[&frame, level](render::FrameGraphPassBuilder& builder)
				{
					DeclareSceneDown(frame, builder, level);
				},
				[&frame, level](const render::FrameGraphPassContext& context)
				{
					RecordSceneDown(frame, context, level);
				}
			);
		}

		AddPass
		(
			frame.m_Graph,
			"SceneAtlas",
			[&frame](render::FrameGraphPassBuilder& builder)
			{
				DeclareSceneAtlas(frame, builder);
			},
			[&frame](const render::FrameGraphPassContext& context)
			{
				RecordSceneAtlas(frame, context);
			}
		);

		// The transmission pass: same colour and depth attachments, loaded; the surfaces refract the atlas.
		AddPass
		(
			frame.m_Graph,
			"Transmission",
			[&frame](render::FrameGraphPassBuilder& builder)
			{
				if (frame.m_HasShadow)
				{
					SampleTexture(builder, frame.m_ShadowTexture);
				}

				SampleTexture(builder, frame.m_SceneAtlas);
				WriteColorAttachment(builder, frame.m_HdrColor, { .m_KeepsContents = true });
				render::WriteDepthAttachment(builder, frame.m_ViewerDepth, { .m_KeepsContents = true });
			},
			[&frame](const render::FrameGraphPassContext& context)
			{
				RecordCameraPass
				(
					frame,
					frame.m_DrawLists.m_TransmissionBatches,
					DrawPass::TRANSMISSION,
					render::ResolveGraphTexture(context, frame.m_SceneAtlas)
				);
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

	// The constants of the post passes: exposure and the bloom settings (the bloom level count is what the picture can hold).
	void FillPostConstants(ViewerFrame& frame, const render::ViewerCamera& view)
	{
		const render::ModelViewer& viewer = frame.m_Viewer;
		const render::ViewerBloomSettings& bloom = viewer.m_Bloom;
		frame.m_BloomLevels = bloom.m_IsEnabled && bloom.m_Intensity > 0.0f
			? render::ViewerBloomLevelCount(viewer.m_Width, viewer.m_Height, bloom.m_LevelCount)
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
		render::GraphicsPipelineHandle pipeline,
		ViewerPostConstants constants,
		u32 firstWidth,
		u32 firstHeight,
		render::TextureHandle first,
		render::TextureHandle second
	)
	{
		constants.m_Texel[0] = 1.0f / static_cast<f32>(firstWidth);
		constants.m_Texel[1] = 1.0f / static_cast<f32>(firstHeight);
		const render::TextureHandle textures[2] = { first, second };
		const render::SamplerHandle samplers[2] =
		{
			frame.m_Viewer.m_PostSampler,
			frame.m_Viewer.m_PostSampler,
		};

		render::BindGraphicsPipeline(frame.m_Device, pipeline);
		PushFragmentConstants(frame.m_Device, frame.m_Cost, 0, &constants, sizeof constants);
		BindFragmentTextures(frame.m_Device, 0, textures, samplers, core::IsNullHandle(second) ? 1 : 2);

		Draw(frame.m_Device, 3, 1, 0, 0);
		++frame.m_Cost.m_PostPasses;
		++frame.m_Cost.m_TrianglesSubmitted;
	}

	// Creates the texture of a bloom level (down or up chain) and makes it the pass's colour attachment.
	void DeclareBloomLevel(ViewerFrame& frame, render::FrameGraphPassBuilder& builder, u32 level, bool isUp)
	{
		CORE_ASSERT(level < render::VIEWER_MAX_BLOOM_LEVELS);
		const render::ModelViewer& viewer = frame.m_Viewer;
		char* name = frame.m_BloomNames[isUp ? 1 : 0][level];
		std::snprintf(name, sizeof frame.m_BloomNames[0][0], isUp ? "ViewerBloomUp%u" : "ViewerBloomDown%u", level);

		render::FrameGraphTexture& texture = isUp ? frame.m_BloomUp[level] : frame.m_BloomDown[level];
		texture = CreateTransientTexture
		(
			builder,
			{
				.m_DebugName = name,
				.m_Width = BloomLevelExtent(viewer.m_Width, level),
				.m_Height = BloomLevelExtent(viewer.m_Height, level),
				.m_Format = viewer.m_HdrFormat,
			}
		);

		WriteColorAttachment(builder, texture, {});
	}

	// Records a bloom down level: the bright pass of the scene for level 0, else a downsample of the level before.
	void RecordBloomDown(ViewerFrame& frame, const render::FrameGraphPassContext& context, u32 level)
	{
		const render::ModelViewer& viewer = frame.m_Viewer;
		RecordPost
		(
			frame,
			level == 0 ? viewer.m_BloomBrightPipeline : viewer.m_BloomDownPipeline,
			frame.m_PostConstants,
			level == 0 ? viewer.m_Width : BloomLevelExtent(viewer.m_Width, level - 1),
			level == 0 ? viewer.m_Height : BloomLevelExtent(viewer.m_Height, level - 1),
			render::ResolveGraphTexture(context, level == 0 ? frame.m_HdrColor : frame.m_BloomDown[level - 1]),
			render::TextureHandle{}
		);
	}

	// Records a bloom up level: the coarser up level added to the down level of the same size.
	void RecordBloomUp(ViewerFrame& frame, const render::FrameGraphPassContext& context, u32 level)
	{
		const render::ModelViewer& viewer = frame.m_Viewer;
		RecordPost
		(
			frame,
			viewer.m_BloomUpPipeline,
			frame.m_PostConstants,
			BloomLevelExtent(viewer.m_Width, level + 1),
			BloomLevelExtent(viewer.m_Height, level + 1),
			render::ResolveGraphTexture(context, frame.m_BloomUp[level + 1]),
			render::ResolveGraphTexture(context, frame.m_BloomDown[level])
		);
	}

	// Bloom levels (each half the size of the one before, the first half the picture): the down chain, then the up chain.
	void AddBloomPasses(ViewerFrame& frame)
	{
		const u32 bloomLevels = frame.m_BloomLevels;
		CORE_ASSERT(bloomLevels <= render::VIEWER_MAX_BLOOM_LEVELS);

		for (u32 level = 0; level < bloomLevels; ++level)
		{
			AddPass
			(
				frame.m_Graph,
				level == 0 ? "BloomBright" : "BloomDown",
				[&frame, level](render::FrameGraphPassBuilder& builder)
				{
					SampleTexture(builder, level == 0 ? frame.m_HdrColor : frame.m_BloomDown[level - 1]);

					DeclareBloomLevel(frame, builder, level, false);
				},
				[&frame, level](const render::FrameGraphPassContext& context)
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
				[&frame, level](render::FrameGraphPassBuilder& builder)
				{
					SampleTexture(builder, frame.m_BloomUp[level + 1]);
					SampleTexture(builder, frame.m_BloomDown[level]);
					DeclareBloomLevel(frame, builder, level, true);
				},
				[&frame, level](const render::FrameGraphPassContext& context)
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
			[&frame](render::FrameGraphPassBuilder& builder)
			{
				SampleTexture(builder, frame.m_HdrColor);

				if (frame.m_BloomLevels != 0)
				{
					SampleTexture(builder, frame.m_BloomUp[0]);
				}

				WriteColorAttachment(builder, frame.m_Target, {});
			},
			[&frame](const render::FrameGraphPassContext& context)
			{
				const render::TextureHandle scene = render::ResolveGraphTexture(context, frame.m_HdrColor);
				RecordPost
				(
					frame,
					frame.m_Viewer.m_CompositePipeline,
					frame.m_PostConstants,
					frame.m_Viewer.m_Width,
					frame.m_Viewer.m_Height,
					scene,
					frame.m_BloomLevels != 0 ? render::ResolveGraphTexture(context, frame.m_BloomUp[0])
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

	// Compiles and runs the frame graph, then submits the frame; fills the timings of the cost from graphStart on.
	bool FinishFrame(ViewerFrame& frame, f64 setupStart, f64 graphStart, std::vector<u8>* pixels)
	{
		render::Device& device = frame.m_Device;
		render::ViewerFrameCost& cost = frame.m_Cost;
		render::ModelViewer& viewer = frame.m_Viewer;
		render::FrameGraph& graph = frame.m_Graph;
		render::FrameGraphExecuteResult executed;
		const bool isGraphValid = CompileFrameGraph(graph, viewer.m_FrameGraphPool);
		const f64 recordStart = render::GetTimeInSeconds();
		cost.m_GraphMs = GetMilliseconds(graphStart, recordStart) - cost.m_DrawListMs;

		if (isGraphValid)
		{
			// the instance rows and indices must be on the GPU before the passes read them
			FlushUploads(device);
			cost.m_BytesUploaded = device.m_BytesUploadedThisFrame;

			// The viewer's passes have no prepare step and it holds no job system.
			executed = render::ExecuteFrameGraph
			(
				graph,
				viewer.m_FrameGraphPool,
				viewer.m_FrameGraphGpuPool,
				device,
				render::RenderContext{}
			);

			TrimGPUPool(viewer.m_FrameGraphPool, viewer.m_FrameGraphGpuPool, device);
		}
		else
		{
			CORE_LOG_ERROR("render: viewer frame graph invalid: %s", DescribeFrameGraph(graph).c_str());
		}

		const f64 submitStart = render::GetTimeInSeconds();
		cost.m_RecordMs = GetMilliseconds(recordStart, submitStart);
		const bool isSubmitted = render::FinishFrameGraph(device, executed, pixels);

		if (!isSubmitted)
		{
			viewer.m_IsInstanceBufferDirty = true; // the copy of the rows may not have run
		}

		const f64 frameEnd = render::GetTimeInSeconds();
		cost.m_SubmitMs = GetMilliseconds(submitStart, frameEnd);
		cost.m_TotalMs = GetMilliseconds(setupStart, frameEnd);

		return isSubmitted && executed.m_Ok;
	}
} // namespace

namespace render
{

	bool ViewerRender(render::ModelViewer& viewer, const render::ViewerCamera& requestedView, std::vector<u8>* pixels)
	{
		PROFILE_ZONE("render::ViewerRender");

		// a viewer that was destroyed has no device
		if (viewer.m_Device == nullptr)
		{
			return false;
		}

		// documented ranges, never NaN matrices
		const render::ViewerCamera view = render::ClampViewerCamera(requestedView);

		render::Device& device = *viewer.m_Device;

		const bool isSpecularNull = core::IsNullHandle(viewer.m_SpecularCube);

		if (viewer.m_Draws.m_Count == 0 || isSpecularNull)
		{
			return false;
		}

		ViewerFrame frame(device, viewer);
		render::ViewerFrameCost& cost = frame.m_Cost;
		cost = {};
		const f64 setupStart = render::GetTimeInSeconds();
		SetUpCamera(frame, view);
		FillFrameConstants(frame, view);
		ViewerPollGraphMaterial(viewer);
		frame.m_UsesGraphMaterial = viewer.m_UsesGraphMaterial && IsComplete(viewer.m_GraphPipelines);

		const f64 beginFrameStart = render::GetTimeInSeconds();
		cost.m_SetupMs = GetMilliseconds(setupStart, beginFrameStart);

		if (!BeginFrame(device))
		{
			return false;
		}

		const f64 graphStart = render::GetTimeInSeconds();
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
