// Source/Render/ModelAsset.h
// A loaded 3D model as plain data (host-free): triangle primitives, metallic-roughness materials, decoded images and a flat list of
// instances (one per primitive of each mesh node, with the node's world transform).
//
// Who uses it:
//   - The glTF importer (GLTFImport.h) produces it.
//   - The model viewer (ViewerSetModel) uploads it into its own buffers, textures and draw list.
//   - CreateModelShowcase copies it into the renderer's mesh, material and instance tables.
//   - Nothing here knows about glTF or the GPU.

#pragma once

#include <atomic>
#include <span>
#include <string>
#include <vector>

#include "Lights.h"
#include "Mesh.h"
#include "ModelMaterial.h"
#include "TextureRole.h"

#include "Core/BasicTypes.h"
#include "Core/Math.h"
#include "Jobs/JobSystem.h"

namespace render
{
	// True once the flag a long import was given is set; without a flag never.
	inline bool IsImportCancelRequested(const std::atomic<bool>* cancel)
	{
		if (cancel == nullptr)
		{
			return false;
		}

		return cancel->load(std::memory_order_relaxed);
	}

	// A decoded 8-bit RGBA image. Colour data (base colour, emissive) is sRGB-encoded, the rest is linear.
	struct ModelImage
	{
		u32 m_Width = 0;
		u32 m_Height = 0;
		bool m_IsSrgb = false;
		std::vector<u8> m_Rgba = {}; // m_Width * m_Height * 4; empty when the file could not be decoded
	};

	// One simplified level of a primitive (MeshOptimize.h): its triangles index the same vertex array as the full mesh.
	struct MeshLOD
	{
		u32 m_FirstIndex = 0; // into ModelPrimitive::m_LodIndices
		u32 m_IndexCount = 0;
		f32 m_Error = 0.0f; // largest deviation from the full mesh in the mesh's local units
	};

	struct ModelPrimitive
	{
		MeshGeometry m_Mesh;
		// index into ModelAsset::m_Materials; NO_MODEL_INDEX = the default material
		u32 m_Material = NO_MODEL_INDEX;
		// TEXCOORD_1 as (u, v) pairs, one per vertex; empty when the primitive has none
		std::vector<f32> m_SecondUv = {};
		// four floats per vertex (xyz, bitangent sign): from the file or MikkTSpace (Tangents.h); empty = none
		std::vector<f32> m_Tangents = {};
		// simplified levels, finest first (empty = the full mesh only)
		std::vector<MeshLOD> m_Lods = {};
		std::vector<u32> m_LodIndices = {}; // the indices of every level, back to back
	};

	// One node of the file's hierarchy (glTF node): name, parent, local translation / rotation (x y z w) / scale. Nodes come parents
	// first. The editor scene (Source/Scene) is filled from these.
	struct ModelNode
	{
		std::string m_Name;
		u32 m_Parent = NO_MODEL_INDEX; // index into ModelAsset::m_Nodes, NO_MODEL_INDEX = a root
		f32 m_Translation[3] = {};
		f32 m_Rotation[4] = { 0.0f, 0.0f, 0.0f, 1.0f };
		f32 m_Scale[3] = { 1.0f, 1.0f, 1.0f };
	};

	// One draw of one primitive at a world transform (the importer also flattens the hierarchy into this world matrix).
	struct ModelInstance
	{
		u32 m_Primitive = 0;
		// index into ModelAsset::m_Nodes of the node that carries the mesh, NO_MODEL_INDEX for built-in models
		u32 m_Node = NO_MODEL_INDEX;
		// overrides the primitive's material when set (one mesh, many looks)
		u32 m_Material = NO_MODEL_INDEX;
		core::Affine m_WorldFromLocal;
		// The world transform mirrors space (negative determinant), which turns every triangle's winding around: the draw then
		// needs clockwise front faces, as the glTF specification asks. Set by the importer from m_WorldFromLocal.
		bool m_IsMirrored = false;
	};

	struct ModelAsset
	{
		std::string m_Name;
		// the file's own asset.copyright, for the licence list next to test assets
		std::string m_Copyright;
		std::vector<ModelPrimitive> m_Primitives;
		std::vector<ModelMaterial> m_Materials;
		std::vector<ModelImage> m_Images;
		std::vector<ModelSampler> m_Samplers;
		std::vector<ModelNode> m_Nodes; // the file's node hierarchy; empty for built-in models
		std::vector<ModelInstance> m_Instances;
		// KHR_lights_punctual lights of the file, in model space (position and direction already transformed by the node)
		std::vector<LightRecord> m_Lights;
		core::Sphere m_BoundingSphere; // all instances together, in model space
	};

	// The mip chain of one image: level 0 is the image itself, each next level halves the size, rounding down, to 1 x 1
	// (box filter, rounded; an odd size reads three weighted texels, MipFootprint.h). Each texel is made by FilterMipLevelRow
	// (MipFilter.h), the filter BuildMipChain (TextureCompression.h) uses too, so for the same role both give the same bytes:
	// the colour of an sRGB COLOR image (ModelImage::m_IsSrgb) is averaged in linear light and weighted by alpha where alpha
	// differs, a NORMAL image is renormalised, the rest is averaged as stored.
	struct ImageMipChain
	{
		std::vector<std::vector<u8>> m_Levels; // RGBA8 per level, level 0 first
		std::vector<u32> m_Widths;
		std::vector<u32> m_Heights;
	};

	// Where the bytes of level 0 are: a chain that waits beside its image needs no second copy of the largest level.
	enum class MipChainBase : u8
	{
		COPIED,
		LEFT_IN_IMAGE, // m_Levels[0] is empty
	};

	inline constexpr u32 MIP_ROWS_PER_JOB = 16; // rows of the level being filtered, per job
	// `role` is how the image is used (ClassifyModelImages). An image without pixels gives an empty chain. With `jobs` the
	// rows of each level are filtered in parallel on the job system the caller owns; without it on the calling thread. Same
	// result either way.
	ImageMipChain BuildImageMipChain
	(
		const ModelImage& image,
		TextureRole role,
		jobs::JobSystem* jobs = nullptr,
		MipChainBase base = MipChainBase::COPIED
	);

	inline constexpr u32 MODEL_SECOND_UV_FLOATS = 2; // per vertex of ModelPrimitive::m_SecondUv
	inline constexpr u32 MODEL_TANGENT_FLOATS = 4; // per vertex of ModelPrimitive::m_Tangents

	// Orders `drawOrder` (indices into `centers`) back to front: farthest from `eye` first, so nearer surfaces blend over farther
	// ones. Stable, so equal distances keep their order. Used by the transparent pass of the viewer. `sortScratch` is working
	// storage the caller keeps (two u64 per draw: the distance keys and the radix sort's other buffer); nothing is allocated once it
	// has held the whole order. A NaN distance sorts as farther than any other.
	void SortBackToFront
	(
		std::vector<u32>& drawOrder,
		const std::vector<core::Vec3>& centers,
		core::Vec3 eye,
		std::vector<u64>& sortScratch
	);

	// Orders `drawOrder` front to back: nearest to `eye` first, so the depth test can reject the pixels of farther opaque
	// surfaces before they are shaded. Stable, with the same working storage as SortBackToFront.
	void SortFrontToBack
	(
		std::vector<u32>& drawOrder,
		const std::vector<core::Vec3>& centers,
		core::Vec3 eye,
		std::vector<u64>& sortScratch
	);

	// Splits the rotation / scale / translation out of an affine matrix (no shear: scale is the length of each column). `rotation` is a unit
	// quaternion x y z w. The inverse of composing translation * rotation * scale. A mirroring matrix (negative determinant) gets
	// a negative x scale, so the rotation stays a proper rotation. A zero scale loses its column: the rotation keeps the others.
	void DecomposeAffine(const core::Affine& matrix, f32 (&translation)[3], f32 (&rotation)[4], f32 (&scale)[3]);

	// Fills m_BoundingSphere from the instances' primitive bounds.
	void ComputeModelBounds(ModelAsset& model);

	// Gives the model exactly `instanceCount` instances for load tests: copies of its instance list side by side on a cubic
	// lattice (the first copy stays where it is, the last may be partial, a smaller count drops instances from the end), and
	// new bounds. A model without instances stays empty. Lights are not copied.
	void RepeatModelInstances(ModelAsset& model, u32 instanceCount);

	// The classic material test: a grid of spheres, metallic 0 to 1 down the rows, roughness 0.05 to 1 along the columns, one
	// base colour. Needs no file, so it is the golden image and the viewer's built-in model.
	ModelAsset MakeMaterialGridModel(u32 columns, u32 rows);

	// The material grid above a ground plane, with a cube on the ground in front of it, so that the picture has shadow casters
	// and a surface that receives them. No lights of its own (the viewer adds them, PrismLabRender --light).
	ModelAsset MakeLitGridModel(u32 columns, u32 rows);

	// Alpha test scene: a row of coloured spheres seen through three alpha-blended panes (different alpha and tint) plus one
	// alpha-masked checker card, all in front of a lit back wall. Exercises the sorted transparent pass and masked shadows.
	ModelAsset MakeAlphaBlendModel();

	// Clearcoat and texture transform scene: a row of spheres, each with a checker texture and a different KHR_texture_transform
	// (identity, scaled, rotated, offset, UV set 1), and a row of clearcoated spheres (clearcoat 0 to 1, rough base).
	ModelAsset MakeClearcoatTransformModel();

	// KHR_materials_transmission / volume scene: glass objects (clear, tinted by volume attenuation, frosted, a thin pane) and an opaque
	// control sphere in front of a backdrop of coloured stripes and a ground plane. Shows refraction, absorption and roughness blur.
	ModelAsset MakeTransmissionModel();

	// A sphere with a tangent-space normal map of round bumps (a grid of domes), lit from the sky and any lights: it shows whether the
	// tangent frame is right (the domes must look convex from every side). The primitive has no tangents yet; GenerateModelTangents
	// (Tangents.h) adds them, and the viewer then uses them instead of the screen-space derivative frame.
	ModelAsset MakeNormalMapModel();
} // namespace render
