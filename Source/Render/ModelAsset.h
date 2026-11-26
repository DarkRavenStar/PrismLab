// Source/Render/ModelAsset.h
// A loaded 3D model as plain data (host-free): triangle primitives, metallic-roughness materials, decoded images and a flat list of
// instances (one per primitive of each mesh node, with the node's world transform). The glTF importer (GltfImport.h)
// produces it. The model viewer (ViewerSetModel) uploads it into its own buffers, textures and draw list, and
// CreateModelShowcase copies it into the renderer's mesh, material and instance tables. Nothing here knows about glTF
// or the GPU.
#pragma once

#include <span>
#include <string>
#include <vector>

#include "Lights.h"
#include "Mesh.h"
#include "ModelMaterial.h"

#include "Core/BasicTypes.h"
#include "Core/Math.h"
#include "Jobs/JobSystem.h"

namespace render
{
	// A decoded 8-bit RGBA image. Colour data (base colour, emissive) is sRGB-encoded, the rest is linear.
	struct ModelImage
	{
		u32 m_Width = 0;
		u32 m_Height = 0;
		bool m_IsSrgb = false;
		std::vector<u8> m_Rgba; // m_Width * m_Height * 4; empty when the file could not be decoded
	};

	// One simplified level of a primitive (MeshOptimize.h): its triangles index the same vertex array as the full mesh.
	struct MeshLod
	{
		u32 m_FirstIndex = 0; // into ModelPrimitive::m_LodIndices
		u32 m_IndexCount = 0;
		f32 m_Error = 0.0f; // largest deviation from the full mesh in the mesh's local units
	};

	struct ModelPrimitive
	{
		MeshGeometry m_Mesh;
		u32 m_Material = NO_INDEX; // index into ModelAsset::m_Materials; NO_INDEX = the default material
		std::vector<f32>
			m_SecondUv = {}; // TEXCOORD_1 as (u, v) pairs, one per vertex; empty when the primitive has none
		std::vector<f32>
			m_Tangents = {}; // four floats per vertex (xyz, bitangent sign): from the file or MikkTSpace (Tangents.h); empty = none
		std::vector<MeshLod> m_Lods = {}; // simplified levels, finest first (empty = the full mesh only)
		std::vector<u32> m_LodIndices = {}; // the indices of every level, back to back
	};

	// One node of the file's hierarchy (glTF node): name, parent, local translation / rotation (x y z w) / scale. Nodes come parents
	// first. The editor scene (Source/Scene) is filled from these.
	struct ModelNode
	{
		std::string m_Name;
		u32 m_Parent = NO_INDEX; // index into ModelAsset::m_Nodes, NO_INDEX = a root
		f32 m_Translation[3] = {};
		f32 m_Rotation[4] = { 0.0f, 0.0f, 0.0f, 1.0f };
		f32 m_Scale[3] = { 1.0f, 1.0f, 1.0f };
	};

	// One draw of one primitive at a world transform (the importer also flattens the hierarchy into this world matrix).
	struct ModelInstance
	{
		u32 m_Primitive = 0;
		u32 m_Node =
			NO_INDEX; // index into ModelAsset::m_Nodes of the node that carries the mesh, NO_INDEX for built-in models
		u32 m_Material = NO_INDEX; // overrides the primitive's material when set (one mesh, many looks)
		core::Affine m_WorldFromLocal;
		// The world transform mirrors space (negative determinant), which turns every triangle's winding around: the draw then
		// needs clockwise front faces, as the glTF specification asks. Set by the importer from m_WorldFromLocal.
		bool m_IsMirrored = false;
	};

	struct ModelAsset
	{
		std::string m_Name;
		std::string m_Copyright; // the file's own asset.copyright, for the licence list next to test assets
		std::vector<ModelPrimitive> m_Primitives;
		std::vector<ModelMaterial> m_Materials;
		std::vector<ModelImage> m_Images;
		std::vector<ModelSampler> m_Samplers;
		std::vector<ModelNode> m_Nodes; // the file's node hierarchy; empty for built-in models
		std::vector<ModelInstance> m_Instances;
		std::vector<LightRecord>
			m_Lights; // KHR_lights_punctual lights of the file, in model space (position and direction already transformed by the node)
		core::Sphere m_BoundingSphere; // all instances together, in model space
	};

	// The mip chain of one image: level 0 is the image itself, each next level halves the size (box filter, rounded; odd edges
	// clamp), down to 1 x 1.
	struct ImageMipChain
	{
		std::vector<std::vector<u8>> m_Levels; // RGBA8 per level, level 0 first
		std::vector<u32> m_Widths;
		std::vector<u32> m_Heights;
	};
	ImageMipChain BuildImageMipChain(const ModelImage& image);

	// Mip chains for the images of the model that decoded and have a non-zero byte in `isChainNeeded` (one byte per image,
	// FindUncompressedModelImages in TextureCompression.h); every other element is an empty chain, so no memory is spent on it.
	// With `jobs` the images run in parallel on the job system the caller owns (one task per image); without it they run one
	// after the other. Same result either way.
	std::vector<ImageMipChain> BuildModelMipChains(
		const ModelAsset& model,
		std::span<const u8> isChainNeeded,
		jobs::JobSystem* jobs
	);

	constexpr u32 MODEL_SECOND_UV_FLOATS = 2; // per vertex of ModelPrimitive::m_SecondUv
	constexpr u32 MODEL_TANGENT_FLOATS = 4; // per vertex of ModelPrimitive::m_Tangents

	// Where one primitive's vertices start, in bytes, in each of the three vertex streams the model viewer binds.
	struct PrimitiveStreamSlice
	{
		u32 m_VertexOffset = 0; // into ModelVertexStreams::m_Vertices
		u32 m_SecondUvOffset = 0; // into m_SecondUvs; 0 in the zero stream without m_HasSecondUv
		u32 m_TangentOffset = 0; // into m_Tangents; 0 in the zero stream without m_HasTangents
		bool m_HasSecondUv = false;
		bool m_HasTangents = false;
		bool operator==(const PrimitiveStreamSlice&) const = default;
	};

	// The vertex data of every primitive of a model, back to back. The two optional streams hold only the primitives that have
	// the attribute (an array of the wrong size counts as absent). A primitive without it reads zeros from one zero stream all
	// such primitives share, m_ZeroStreamBytes long: enough for the largest of them.
	struct ModelVertexStreams
	{
		std::vector<Vertex> m_Vertices;
		std::vector<f32> m_SecondUvs; // MODEL_SECOND_UV_FLOATS per vertex
		std::vector<f32> m_Tangents; // MODEL_TANGENT_FLOATS per vertex
		u64 m_ZeroStreamBytes = 0; // 0 when every primitive has both attributes
		std::vector<PrimitiveStreamSlice> m_Slices; // one per ModelAsset::m_Primitives element
	};
	// The offsets are u32: a caller refuses a model whose m_Vertices (the largest stream) does not fit one buffer.
	ModelVertexStreams BuildModelVertexStreams(const ModelAsset& model);

	// Orders `drawOrder` (indices into `centers`) back to front: farthest from `eye` first, so nearer surfaces blend over farther
	// ones. Stable, so equal distances keep their order. Used by the transparent pass of the viewer. `mergeScratch` is working
	// storage the caller keeps; the two vectors may trade buffers, and nothing is allocated once both can hold the whole order.
	void SortBackToFront(
		std::vector<u32>& drawOrder,
		const std::vector<core::Vec3>& centers,
		core::Vec3 eye,
		std::vector<u32>& mergeScratch
	);

	// Splits the rotation / scale / translation out of an affine matrix (no shear: scale is the length of each column). `rotation` is a unit
	// quaternion x y z w. The inverse of composing translation * rotation * scale. A mirroring matrix (negative determinant) gets
	// a negative x scale, so the rotation stays a proper rotation.
	void DecomposeAffine(const core::Affine& matrix, f32 (&translation)[3], f32 (&rotation)[4], f32 (&scale)[3]);

	// Fills m_Bounds from the instances' primitive bounds.
	void ComputeModelBounds(ModelAsset& model);

	// The classic material test: a grid of spheres, metallic 0 to 1 down the rows, roughness 0.05 to 1 along the columns, one
	// base colour. Needs no file, so it is the golden image and the viewer's built-in model.
	ModelAsset MakeMaterialGridModel(u32 columns, u32 rows);

	// The material grid standing above a ground plane, with a cube on the ground in front of it: something to cast shadows on
	// something. No lights of its own (the viewer adds them, prismlab_render --light).
	ModelAsset MakeLitGridModel(u32 columns, u32 rows);

	// Alpha test scene: a row of coloured spheres seen through three alpha-blended panes (different alpha and tint) plus one
	// alpha-masked checker card, all in front of a lit back wall. Exercises the sorted transparent pass and masked shadows.
	ModelAsset MakeAlphaBlendModel();

	// Clearcoat and texture transform scene: a row of spheres, each with a checker texture and a different KHR_texture_transform
	// (identity, scaled, rotated, offset, UV set 1), and a row of clearcoated spheres (clearcoat 0 to 1, rough base).
	ModelAsset MakeClearcoatTransformModel();

	// A sphere with a tangent-space normal map of round bumps (a grid of domes), lit from the sky and any lights: it shows whether the
	// tangent frame is right (the domes must look convex from every side). The primitive has no tangents yet; GenerateModelTangents
	// (Tangents.h) adds them, and the viewer then uses them instead of the screen-space derivative frame.
	ModelAsset MakeNormalMapModel();
} // namespace render
