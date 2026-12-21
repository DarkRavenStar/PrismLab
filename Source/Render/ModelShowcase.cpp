// Source/Render/ModelShowcase.cpp

#include "ModelShowcase.h"

#include <algorithm>
#include <cmath>

#include "MeshOptimize.h"

namespace
{

	// Model space to a unit-sized, centred model: scale to a bounding sphere of radius 0.5, move the centre to the origin.
	core::Affine NormalizingTransform(const render::ModelAsset& model)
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
		{
			{ 1.0f, 1.0f, 1.0f },
			{ 1.0f, 0.55f, 0.45f },
			{ 0.5f, 0.85f, 0.5f },
			{ 0.5f, 0.6f, 1.0f },
			{ 1.0f, 0.9f, 0.4f },
			{ 0.9f, 0.5f, 0.9f },
			{ 0.5f, 0.95f, 0.95f },
			{ 0.7f, 0.7f, 0.7f },
		};

		for (u32 c = 0; c < 3; ++c)
		{
			tint[c] = PATTERN[variant % 8][c];
		}
	}

	// A copy of `primitive` whose vertices carry its tangents (Vertex::m_Tangent), so the scene tables hold them. A primitive
	// without tangents (or with a count that does not match its vertices) keeps all-zero ones: the shader derives the frame.
	render::ModelPrimitive WithVertexTangents(const render::ModelPrimitive& primitive)
	{
		render::ModelPrimitive copy = primitive;
		const size_t vertexCount = copy.m_Mesh.m_Vertices.size();

		if (primitive.m_Tangents.size() != vertexCount * render::MODEL_TANGENT_FLOATS)
		{
			return copy;
		}

		for (size_t v = 0; v < vertexCount; ++v)
		{
			render::PackTangent(&primitive.m_Tangents[v * render::MODEL_TANGENT_FLOATS], copy.m_Mesh.m_Vertices[v].m_Tangent);
		}

		return copy;
	}

	// Levels the showcase builds for a primitive that came without any: the GPU culler picks per instance by screen-space error.
	constexpr u32 SHOWCASE_LOD_COUNT = render::MAX_GPU_LOD_COUNT - 1;
	// each level keeps about this share of the indices of the one before; the error limit is MeshOptimizeOptions' default
	constexpr f32 SHOWCASE_LOD_INDEX_RATIO = 0.25f;
	// below this many indices a mesh is not worth simplifying
	constexpr size_t MIN_INDICES_FOR_LODS = 3 * 2;

	// The simplified levels of `primitive`: its own when the importer made them, else built here (meshoptimizer, the vertices
	// and the full mesh stay as they are). `built` keeps the indices the returned views point into.
	std::vector<render::MeshLODSource> LevelsOf(const render::ModelPrimitive& primitive, render::ModelPrimitive& built)
	{
		const render::ModelPrimitive* source = &primitive;

		const bool hasNoLods = primitive.m_Lods.empty();
		const size_t indexCount = primitive.m_Mesh.m_Indices.size();

		if (hasNoLods && indexCount >= MIN_INDICES_FOR_LODS)
		{
			render::MeshOptimizeOptions options;
			options.m_IsCacheOptimized = false;
			options.m_IsFetchOptimized = false;
			options.m_LodCount = SHOWCASE_LOD_COUNT;
			options.m_LodIndexRatio = SHOWCASE_LOD_INDEX_RATIO;
			built.m_Mesh = primitive.m_Mesh;
			render::OptimizePrimitive(built, options);
			source = &built;
		}

		std::vector<render::MeshLODSource> levels;
		const u64 lodIndexTotal = source->m_LodIndices.size();
		f32 previousError = 0.0f;

		for (const render::MeshLOD& lod : source->m_Lods)
		{
			// whole triangles inside m_LodIndices, finite non-negative errors that do not shrink (AddMesh checks the vertices)
			const u64 lodEnd = static_cast<u64>(lod.m_FirstIndex) + lod.m_IndexCount;

			const bool isWholeTriangles = lod.m_IndexCount >= 3 && lod.m_IndexCount % 3 == 0;
			const bool isInsideIndices = lodEnd <= lodIndexTotal;
			const bool isErrorFinite = std::isfinite(lod.m_Error);
			const bool isErrorShrinking = lod.m_Error < previousError;

			if (!isWholeTriangles || !isInsideIndices || !isErrorFinite || isErrorShrinking)
			{
				continue;
			}

			previousError = lod.m_Error;
			levels.push_back(
			{
				.m_Indices = source->m_LodIndices.data() + lod.m_FirstIndex,
				.m_IndexCount = lod.m_IndexCount,
				.m_Error = lod.m_Error,
			});
		}

		return levels;
	}

	// Per model: a mesh per primitive, a material per (model material, tint variant) plus one default per variant.
	struct ModelHandles
	{
		std::vector<render::MeshHandle> m_Meshes;
		// [(material index) * variants + variant]; the last block is the default
		std::vector<render::MaterialHandle> m_Materials;
		core::Affine m_NormalizingTransform;
	};

	// The number of the image a texture slot reads (imageBase + image index), or NO_MATERIAL_TEXTURE when the slot has no
	// usable image or the caller wants factors only (imageBase == NO_MODEL_INDEX).
	u32 ImageNumber(const render::ModelAsset& model, const render::ModelTextureSlot& slot, u32 imageBase)
	{
		const size_t imageCount = model.m_Images.size();

		if (imageBase == render::NO_MODEL_INDEX || slot.m_Image == render::NO_MODEL_INDEX || slot.m_Image >= imageCount)
		{
			return render::NO_MATERIAL_TEXTURE;
		}

		return imageBase + slot.m_Image;
	}

	// The record for one (model material, tint variant) pair; `material` equal to the material count is the default one.
	// The glTF factors are copied as they are (base colour scaled by the variant tint); the texture fields hold image numbers.
	render::MaterialRecord MakeShowcaseMaterialRecord(
		const render::ModelAsset& model,
		size_t material,
		u32 variant,
		u32 imageBase
	)
	{
		render::MaterialRecord record;

		if (material >= model.m_Materials.size())
		{
			return record;
		}

		const render::ModelMaterial& source = model.m_Materials[material];
		f32 tint[3];
		TintFor(variant, tint);

		for (u32 c = 0; c < 3; ++c)
		{
			record.m_BaseColor[c] = source.m_BaseColor[c] * tint[c];
			record.m_Emissive[c] = source.m_Emissive[c] * source.m_EmissiveStrength;
		}

		record.m_Metallic = source.m_Metallic;
		record.m_Roughness = source.m_Roughness;
		record.m_NormalScale = source.m_NormalScale;
		record.m_OcclusionStrength = source.m_OcclusionStrength;
		record.m_BaseColorTexture = ImageNumber(model, source.m_BaseColorTexture, imageBase);
		record.m_MetallicRoughnessTexture = ImageNumber(model, source.m_MetallicRoughnessTexture, imageBase);
		record.m_NormalTexture = ImageNumber(model, source.m_NormalTexture, imageBase);
		record.m_OcclusionTexture = ImageNumber(model, source.m_OcclusionTexture, imageBase);
		record.m_EmissiveTexture = ImageNumber(model, source.m_EmissiveTexture, imageBase);

		return record;
	}

	// Adds the tint variants of one material to the table and keeps the handles; false when the table is full.
	bool AddMaterialVariants(
		render::MaterialTable& materials,
		const render::ModelAsset& model,
		size_t material,
		u32 variants,
		u32 imageBase,
		ModelHandles& modelHandles
	)
	{
		for (u32 variant = 0; variant < variants; ++variant)
		{
			const render::MaterialRecord record = MakeShowcaseMaterialRecord(model, material, variant, imageBase);

			const render::MaterialHandle handle = AddMaterial(materials, record);

			if (core::IsNullHandle(handle))
			{
				return false;
			}

			modelHandles.m_Materials.push_back(handle);
		}

		return true;
	}

	// Adds every (material, variant) record of one model to the table and keeps the handles; false when the table is full.
	bool AddModelMaterials(
		render::MaterialTable& materials,
		const render::ModelAsset& model,
		u32 variants,
		u32 imageBase,
		ModelHandles& modelHandles
	)
	{
		for (size_t material = 0; material <= model.m_Materials.size(); ++material)
		{
			if (!AddMaterialVariants(materials, model, material, variants, imageBase, modelHandles))
			{
				return false;
			}
		}

		return true;
	}

	// Numbers every image of `model` in the showcase list and returns the number of the first one.
	u32 AddShowcaseImages(render::ShowcaseTextures& textures, const render::ModelAsset& model, size_t modelIndex)
	{
		const u32 imageBase = static_cast<u32>(textures.m_Images.size());

		for (u32 image = 0; image < model.m_Images.size(); ++image)
		{
			textures.m_Images.push_back({ .m_Model = static_cast<u32>(modelIndex), .m_Image = image });
		}

		return imageBase;
	}

	// Adds a mesh per primitive of `model` to the table and keeps the handles; false when the table is full.
	bool AddModelMeshes(render::MeshTable& meshes, const render::ModelAsset& model, ModelHandles& modelHandles)
	{
		for (const render::ModelPrimitive& primitive : model.m_Primitives)
		{
			const render::ModelPrimitive tangented = WithVertexTangents(primitive);
			render::ModelPrimitive builtLevels;
			const render::MeshHandle mesh = AddMesh(meshes, tangented.m_Mesh, LevelsOf(tangented, builtLevels));

			if (core::IsNullHandle(mesh))
			{
				return false;
			}

			modelHandles.m_Meshes.push_back(mesh);
		}

		return true;
	}

	// Adds the instance rows of one copy of `model` at `placement`: one row per node, the placement applied to every node
	// transform in one batch, and records each row's transform below the placement for AnimateStressScene.
	void AddModelCopy(
		render::StressScene& scene,
		const render::ModelAsset& model,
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

		core::ComposeAffines(outer, composed.data(), static_cast<u32>(composed.size()), composed.data());

		size_t nodeIndex = 0;

		for (const render::ModelInstance& instance : model.m_Instances)
		{
			const u32 materialIndex = instance.m_Material != render::NO_MODEL_INDEX
				? instance.m_Material
				: model.m_Primitives[instance.m_Primitive].m_Material;
			const u32 block = materialIndex != render::NO_MODEL_INDEX && materialIndex < model.m_Materials.size()
				? materialIndex
				: static_cast<u32>(model.m_Materials.size());

			// below the placement: what AnimateStressScene composes a moved placement with (node scale included)
			scene.m_RowFromPlacement.push_back(core::Compose(modelHandles.m_NormalizingTransform, instance.m_WorldFromLocal));

			AddInstance
			(
				scene.m_Instances,
				scene.m_Meshes,
				{
					.m_Mesh = modelHandles.m_Meshes[instance.m_Primitive],
					.m_Material = modelHandles.m_Materials[block * variants + variant],
					.m_WorldFromLocal = composed[nodeIndex++],
				}
			);
		}
	}
} // namespace

namespace render
{
	bool CreateModelShowcase(
		render::StressScene& scene,
		const std::vector<const render::ModelAsset*>& models,
		const StressDesc& desc,
		f32 aspect,
		core::Allocator allocator,
		ShowcaseTextures* textures
	)
	{
		scene = render::StressScene{};

		if (textures != nullptr)
		{
			textures->m_Images.clear();
		}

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
			const render::ModelAsset& model = *models[m];
			handles[m].m_NormalizingTransform = NormalizingTransform(model);
			// Every image of the model gets a number; the materials point at them (ShowcaseTextures).
			u32 imageBase = render::NO_MODEL_INDEX;

			if (textures != nullptr)
			{
				imageBase = AddShowcaseImages(*textures, model, m);
			}

			if (!AddModelMeshes(scene.m_Meshes, model, handles[m]))
			{
				return false;
			}

			if (!AddModelMaterials(scene.m_Materials, model, variants, imageBase, handles[m]))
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

		const StressCameraState camera = MakeStressCamera(desc.m_InstanceCount, desc.m_Spacing, aspect, 0.0f);

		scene.m_ViewProjection = camera.m_ViewProjection;
		scene.m_CameraPosition = camera.m_Position;
		scene.m_FarDistance = camera.m_FarDistance;

		return true;
	}
} // namespace render
