// Source/Render/ModelViewerModel.cpp
// The viewer's model data: buffers, images, samplers, materials and draw records, replacing the model, and the
// instance transforms.

#include <algorithm>
#include <cstdint>
#include <cstring>
#include <utility>
#include <vector>

#include "ModelImages.h"
#include "PackedVertex.h"
#include "TextureCache.h"
#include "TextureUpload.h"

#include "Core/Log.h"
#include "Profile/Profile.h"
#include "Render/ModelViewerParts.h"

namespace
{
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
		return filter == render::SamplerFilter::NEAREST
			? render::SamplerFilterMode::NEAREST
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

	// One row of the instance buffer (StructuredBuffer<DrawConstantsVertex> g_Instances: six float4, a 96-byte stride).
	struct DrawConstantsVertex
	{
		f32 m_WorldRows[12];
		f32 m_NormalRows[12];
	};

	static_assert(sizeof(DrawConstantsVertex) == 96);
	// Rows packed into the upload ring per piece: a quarter of the ring, so a large model never asks for more than it holds.
	constexpr u32 INSTANCE_UPLOAD_CHUNK_ROWS = render::UPLOAD_RING_BYTES / 4 / sizeof(DrawConstantsVertex);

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
} // namespace

namespace render
{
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

	void ViewerSetInstanceTransforms
	(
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
	bool BuildModelIndices
	(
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
			{
				.m_DebugName = "ViewerVertices",
				.m_Size = static_cast<u32>(vertexBytes),
				.m_Usage = BUFFER_USAGE_VERTEX,
			}
		);

		viewer.m_Indices = CreateBuffer
		(
			device,
			{
				.m_DebugName = "ViewerIndices",
				.m_Size = static_cast<u32>(indexCount * IndexBytes(viewer.m_IndexType)),
				.m_Usage = BUFFER_USAGE_INDEX,
			}
		);

		viewer.m_InstanceBuffer = CreateBuffer
		(
			device,
			{
				.m_DebugName = "ViewerInstances",
				.m_Size = static_cast<u32>(instanceBytes),
				.m_Usage = BUFFER_USAGE_STORAGE_READ,
			}
		);

		viewer.m_InstanceIndexBuffer = CreateBuffer
		(
			device,
			{
				.m_DebugName = "ViewerInstanceIndices",
				.m_Size = static_cast<u32>(instanceIndexBytes),
				.m_Usage = BUFFER_USAGE_VERTEX,
			}
		);

		const bool hasVertices = !core::IsNullHandle(viewer.m_Vertices);
		const bool hasIndices = !core::IsNullHandle(viewer.m_Indices);
		const bool hasInstanceBuffer = !core::IsNullHandle(viewer.m_InstanceBuffer);
		const bool hasInstanceIndexBuffer = !core::IsNullHandle(viewer.m_InstanceIndexBuffer);

		return hasVertices && hasIndices && hasInstanceBuffer && hasInstanceIndexBuffer;
	}

	// Uploads the vertices, the indices and the default textures, and creates the model's image textures (into imageTextures).
	static bool UploadModelGeometryAndImages
	(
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
			const bool isEqual = other.m_WrapU == sampler.m_WrapU &&
				other.m_WrapV == sampler.m_WrapV &&
				other.m_MagFilter == sampler.m_MagFilter &&
				other.m_MinFilter == sampler.m_MinFilter &&
				other.m_MipFilter == sampler.m_MipFilter &&
				other.m_UsesMips == sampler.m_UsesMips;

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
	static void FillMaterialTextures
	(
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
	static u32 BuildViewerMaterials
	(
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
	void BuildViewerDraws
	(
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

	bool ViewerSetModel
	(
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
} // namespace render
