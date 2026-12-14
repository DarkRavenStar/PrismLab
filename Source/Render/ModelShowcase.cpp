// Source/Render/ModelShowcase.cpp
#include "ModelShowcase.h"

#include <algorithm>
#include <cmath>

#include "MeshOptimize.h"

namespace
{
	using render::MaterialHandle;
	using render::MaterialRecord;
	using render::MaterialTable;
	using render::MAX_GPU_LOD_COUNT;
	using render::MeshHandle;
	using render::MeshLOD;
	using render::MeshLODSource;
	using render::MeshOptimizeOptions;
	using render::ModelAsset;
	using render::ModelImage;
	using render::ModelInstance;
	using render::ModelMaterial;
	using render::ModelPrimitive;
	using render::ModelTextureSlot;
	using render::NO_INDEX;
	using render::OptimizePrimitive;
	using render::StressScene;

	// Model space to a unit-sized, centred model: scale to a bounding sphere of radius 0.5, move the centre to the origin.
	core::Affine NormalizingTransform(const ModelAsset& model)
	{
		const f32 scale = 0.5f / std::fmax(model.m_BoundingSphere.m_Radius, 1e-4f);
		core::Affine normalizingTransform = core::MakeAffine({}, 0.0f, scale);
		normalizingTransform.m_Values[3] = -model.m_BoundingSphere.m_Center.x * scale;
		normalizingTransform.m_Values[7] = -model.m_BoundingSphere.m_Center.y * scale;
		normalizingTransform.m_Values[11] = -model.m_BoundingSphere.m_Center.z * scale;

		return normalizingTransform;
	}

	// A deterministic tint per variant: variant 0 keeps the model's colours, the others scale the channels by a fixed pattern.
	void TintFor(u32 variant, f32 (&tint)[3])
	{
		static const f32 PATTERN[8][3] =
		{ { 1.0f, 1.0f, 1.0f },
		{ 1.0f, 0.55f, 0.45f },
										   { 0.5f, 0.85f, 0.5f },
										   { 0.5f, 0.6f, 1.0f },
										   { 1.0f, 0.9f, 0.4f },
										   { 0.9f, 0.5f, 0.9f },
										   { 0.5f, 0.95f, 0.95f },
										   { 0.7f, 0.7f, 0.7f } };

		for (u32 c = 0; c < 3; ++c)
		{
			tint[c] = PATTERN[variant % 8][c];
		}
	}

	// Levels the showcase builds for a primitive that came without any: the GPU culler picks per instance by screen-space error.
	constexpr u32 SHOWCASE_LOD_COUNT = MAX_GPU_LOD_COUNT - 1;
	// each level keeps about this share of the indices of the one before; the error limit is MeshOptimizeOptions' default
	constexpr f32 SHOWCASE_LOD_INDEX_RATIO = 0.25f;
	// below this many indices a mesh is not worth simplifying
	constexpr size_t MIN_INDICES_FOR_LODS = 3 * 2;

	// The simplified levels of `primitive`: its own when the importer made them, else built here (meshoptimizer, the vertices
	// and the full mesh stay as they are). `built` keeps the indices the returned views point into.
	std::vector<MeshLODSource> LevelsOf(const ModelPrimitive& primitive, ModelPrimitive& built)
	{
		const ModelPrimitive* source = &primitive;

		if (primitive.m_Lods.empty() &&
			primitive.m_Mesh.m_Indices.size() >= MIN_INDICES_FOR_LODS)
		{
			MeshOptimizeOptions options;
			options.m_IsCacheOptimized = false;
			options.m_IsFetchOptimized = false;
			options.m_LodCount = SHOWCASE_LOD_COUNT;
			options.m_LodIndexRatio = SHOWCASE_LOD_INDEX_RATIO;
			built.m_Mesh = primitive.m_Mesh;
			OptimizePrimitive(built, options);
			source = &built;
		}

		std::vector<MeshLODSource> levels;
		const u64 lodIndexTotal = source->m_LodIndices.size();
		f32 previousError = 0.0f;

		for (const MeshLOD& lod : source->m_Lods)
		{
			// whole triangles inside m_LodIndices, finite non-negative errors that do not shrink (AddMesh checks the vertices)
			const u64 lodEnd = static_cast<u64>(lod.m_FirstIndex) + lod.m_IndexCount;

			if (lod.m_IndexCount < 3 || lod.m_IndexCount % 3 != 0 || lodEnd > lodIndexTotal ||
				!std::isfinite(lod.m_Error) || lod.m_Error < previousError)
			{
				continue;
			}

			previousError = lod.m_Error;
			levels.push_back({ .m_Indices = source->m_LodIndices.data() + lod.m_FirstIndex,
							   .m_IndexCount = lod.m_IndexCount,
							   .m_Error = lod.m_Error });
		}

		return levels;
	}

	// The mean colour of an image, one value per channel, 0..1 and linear when the image is sRGB (alpha is left out). Every texel
	// of a small image is read, a regular subset of a large one (about MEAN_SAMPLE_COUNT texels): a mean needs no more.
	struct ImageMean
	{
		f32 m_Rgb[3] = { 1.0f, 1.0f, 1.0f };
	};
	constexpr u64 MEAN_SAMPLE_COUNT = 1u << 16;
	// below it the sRGB curve is a straight line
	constexpr f64 SRGB_LINEAR_SEGMENT_END = 0.04045;

	ImageMean MeanOfImage(const ModelImage& image)
	{
		ImageMean mean;
		const u64 texelCount = static_cast<u64>(image.m_Width) * image.m_Height;

		if (texelCount == 0 || image.m_Rgba.size() < texelCount * 4)
		{
			// an image that did not decode stays neutral white: the factor alone colours the surface
			return mean;
		}

		const u64 stride = std::max<u64>(texelCount / MEAN_SAMPLE_COUNT, 1);
		f64 sum[3] = {};
		u64 count = 0;

		for (u64 texel = 0; texel < texelCount; texel += stride, ++count)
		{
			for (u32 c = 0; c < 3; ++c)
			{
				const f64 value = static_cast<f64>(image.m_Rgba[texel * 4 + c]) / 255.0;
				f64 linear = value;

				if (image.m_IsSrgb)
				{
					linear = value <= SRGB_LINEAR_SEGMENT_END
						? value / 12.92
						: std::pow((value + 0.055) / 1.055, 2.4);
				}

				sum[c] += linear;
			}
		}

		for (u32 c = 0; c < 3; ++c)
		{
			mean.m_Rgb[c] = static_cast<f32>(sum[c] / static_cast<f64>(count));
		}

		return mean;
	}

	// The mean of the image a texture slot reads, or white when the slot has no usable image. Each image is reduced once and the
	// result is shared by every material (and every tint variant, and so every copy) that reads it.
	ImageMean SharedMean(
		const ModelAsset& model,
		std::vector<ImageMean>& cache,
		std::vector<u8>& isCached,
		const ModelTextureSlot& slot
	)
	{
		if (slot.m_Image == NO_INDEX || slot.m_Image >= model.m_Images.size())
		{
			return {};
		}

		if (isCached[slot.m_Image] == 0)
		{
			cache[slot.m_Image] = MeanOfImage(model.m_Images[slot.m_Image]);
			isCached[slot.m_Image] = 1;
		}

		return cache[slot.m_Image];
	}

	// Per model: a mesh per primitive, a material per (model material, tint variant) plus one default per variant.
	struct ModelHandles
	{
		std::vector<MeshHandle> m_Meshes;
		// [(material index) * variants + variant]; the last block is the default
		std::vector<MaterialHandle> m_Materials;
		core::Affine m_NormalizingTransform;
	};

	// The record for one (model material, tint variant) pair; `material` equal to the material count is the default one.
	MaterialRecord MakeShowcaseMaterialRecord(
		const ModelAsset& model,
		size_t material,
		u32 variant,
		std::vector<ImageMean>& imageMeans,
		std::vector<u8>& isMeanCached
	)
	{
		MaterialRecord record;

		if (material >= model.m_Materials.size())
		{
			return record;
		}

		const ModelMaterial& source = model.m_Materials[material];
		f32 tint[3];
		TintFor(variant, tint);
		const ImageMean baseMean =
			SharedMean(model, imageMeans, isMeanCached, source.m_BaseColorTexture);

		const ImageMean metalRoughMean =
			SharedMean(model, imageMeans, isMeanCached, source.m_MetallicRoughnessTexture);

		for (u32 c = 0; c < 3; ++c)
		{
			record.m_BaseColor[c] = source.m_BaseColor[c] * baseMean.m_Rgb[c] * tint[c];
		}

		// blue = metallic
		record.m_Metallic = source.m_Metallic * metalRoughMean.m_Rgb[2];
		// green = roughness
		record.m_Roughness = source.m_Roughness * metalRoughMean.m_Rgb[1];

		return record;
	}

	// Adds every (material, variant) record of one model to the table and keeps the handles; false when the table is full.
	bool AddModelMaterials(
		MaterialTable& materials,
		const ModelAsset& model,
		u32 variants,
		std::vector<ImageMean>& imageMeans,
		std::vector<u8>& isMeanCached,
		ModelHandles& modelHandles
	)
	{
		for (size_t material = 0; material <= model.m_Materials.size(); ++material)
		{
			for (u32 variant = 0; variant < variants; ++variant)
			{
				const MaterialRecord record =
					MakeShowcaseMaterialRecord(model, material, variant, imageMeans, isMeanCached);

				const MaterialHandle handle = AddMaterial(materials, record);

				if (core::IsNullHandle(handle))
				{
					return false;
				}

				modelHandles.m_Materials.push_back(handle);
			}
		}

		return true;
	}

	// Adds the instance rows of one copy of `model` at `placement`: one row per node, the placement applied to every node
	// transform in one batch, and records each row's transform below the placement for AnimateStressScene.
	void AddModelCopy(
		StressScene& scene,
		const ModelAsset& model,
		const ModelHandles& modelHandles,
		const core::Affine& placement,
		u32 variant,
		u32 variants,
		std::vector<core::Affine>& composed
	)
	{
		const core::Affine outer = core::Compose(placement, modelHandles.m_NormalizingTransform);

		// Scene transform propagation: the placement (parent) applied to every node transform of the model in one batch.
		composed.resize(model.m_Instances.size());

		for (size_t n = 0; n < model.m_Instances.size(); ++n)
		{
			composed[n] = model.m_Instances[n].m_WorldFromLocal;
		}

		core::ComposeAffines
		(
			outer,
			composed.data(),
			static_cast<u32>(composed.size()),
			composed.data()
		);

		size_t nodeIndex = 0;

		for (const ModelInstance& instance : model.m_Instances)
		{
			const u32 materialIndex = instance.m_Material != NO_INDEX
				? instance.m_Material
				: model.m_Primitives[instance.m_Primitive].m_Material;
			const u32 block = materialIndex != NO_INDEX && materialIndex < model.m_Materials.size()
				? materialIndex
				: static_cast<u32>(model.m_Materials.size());

			// below the placement: what AnimateStressScene composes a moved placement with (node scale included)
			scene.m_RowFromPlacement.push_back
			(
				core::Compose(modelHandles.m_NormalizingTransform, instance.m_WorldFromLocal)
			);

			AddInstance
			(
				scene.m_Instances,
				scene.m_Meshes,
				{ .m_Mesh = modelHandles.m_Meshes[instance.m_Primitive],
				  .m_Material = modelHandles.m_Materials[block * variants + variant],
				  .m_WorldFromLocal = composed[nodeIndex++] }
			);
		}
	}
} // namespace

namespace render
{
	bool CreateModelShowcase(
		StressScene& scene,
		const std::vector<const ModelAsset*>& models,
		const StressDesc& desc,
		f32 aspect,
		core::Allocator allocator
	)
	{
		scene = StressScene{};

		if (models.empty())
		{
			return false;
		}

		scene.m_Meshes = CreateMeshTable(MAX_MESHES, allocator);
		scene.m_Materials = CreateMaterialTable(MAX_MATERIALS, allocator);
		const u32 variants = std::max(desc.m_MaterialVariantCount, 1u);
		std::vector<ModelHandles> handles(models.size());

		for (size_t m = 0; m < models.size(); ++m)
		{
			const ModelAsset& model = *models[m];
			handles[m].m_NormalizingTransform = NormalizingTransform(model);
			// The tables hold no textures (ModelShowcase.h), so a textured material is stood in for by the mean of its textures:
			// a leather helmet is brown, not white.
			std::vector<ImageMean> imageMeans(model.m_Images.size());
			std::vector<u8> isMeanCached(model.m_Images.size(), 0);

			for (const ModelPrimitive& primitive : model.m_Primitives)
			{
				ModelPrimitive builtLevels;
				const MeshHandle mesh =
					AddMesh(scene.m_Meshes, primitive.m_Mesh, LevelsOf(primitive, builtLevels));

				if (core::IsNullHandle(mesh))
				{
					return false;
				}

				handles[m].m_Meshes.push_back(mesh);
			}

			if (!AddModelMaterials
				(
					scene.m_Materials,
					model,
					variants,
					imageMeans,
					isMeanCached,
					handles[m]
				))
			{
				return false;
			}
		}

		scene.m_SourceInstances = GenerateStressInstances(desc);
		scene.m_Instances = {};
		scene.m_PlacementFirstRow.clear();
		scene.m_RowFromPlacement.clear();
		std::vector<core::Affine> composed;

		for (size_t k = 0; k < scene.m_SourceInstances.size(); ++k)
		{
			scene.m_PlacementFirstRow.push_back(InstanceRowCount(scene.m_Instances));
			const StressInstance& placement = scene.m_SourceInstances[k];
			const size_t modelIndex = k % models.size();
			AddModelCopy
			(
				scene,
				*models[modelIndex],
				handles[modelIndex],
				placement.m_WorldFromLocal,
				placement.m_Material % variants,
				variants,
				composed
			);
		}

		scene.m_PlacementFirstRow.push_back(InstanceRowCount(scene.m_Instances));

		const StressCameraState camera =
			MakeStressCamera(desc.m_InstanceCount, desc.m_Spacing, aspect, 0.0f);

		scene.m_ViewProjection = camera.m_ViewProjection;
		scene.m_CameraPosition = camera.m_Position;
		scene.m_FarDistance = camera.m_FarDistance;

		return true;
	}
} // namespace render
