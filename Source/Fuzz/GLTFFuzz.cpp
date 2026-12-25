// Source/Fuzz/GLTFFuzz.cpp
// Model loading: any bytes as a .gltf or .glb with everything embedded. A model that imports must have every index inside
// the table it points into.

#include <cstddef>

#include "Fuzz/FuzzSupport.h"

#include "Render/GLTFImport.h"

namespace
{
	// every texture a material can name
	constexpr render::ModelTextureSlot render::ModelMaterial::* TEXTURE_SLOTS[] =
	{
		&render::ModelMaterial::m_BaseColorTexture,
		&render::ModelMaterial::m_MetallicRoughnessTexture,
		&render::ModelMaterial::m_NormalTexture,
		&render::ModelMaterial::m_OcclusionTexture,
		&render::ModelMaterial::m_EmissiveTexture,
		&render::ModelMaterial::m_SpecularTexture,
		&render::ModelMaterial::m_SpecularColorTexture,
		&render::ModelMaterial::m_ClearcoatTexture,
		&render::ModelMaterial::m_ClearcoatRoughnessTexture,
		&render::ModelMaterial::m_ClearcoatNormalTexture,
		&render::ModelMaterial::m_TransmissionTexture,
		&render::ModelMaterial::m_SheenTexture,
	};

	bool IsIndexOrNone(u32 index, std::size_t count)
	{
		if (index == render::NO_MODEL_INDEX)
		{
			return true;
		}

		return index < count;
	}

	void CheckIndices(const std::vector<u32>& indices, std::size_t vertexCount)
	{
		for (const u32 index : indices)
		{
			FUZZ_REQUIRE(index < vertexCount, "an index lies outside the vertices");
		}
	}
} // namespace

extern "C" int LLVMFuzzerTestOneInput(const u8* data, std::size_t size)
{
	render::ModelAsset model;
	render::GLTFReport report;

	if (!render::ImportGLTFMemory(data, size, "", model, report))
	{
		return 0;
	}

	for (const render::ModelPrimitive& primitive : model.m_Primitives)
	{
		CheckIndices(primitive.m_Mesh.m_Indices, primitive.m_Mesh.m_Vertices.size());
		CheckIndices(primitive.m_LodIndices, primitive.m_Mesh.m_Vertices.size());
		FUZZ_REQUIRE(IsIndexOrNone(primitive.m_Material, model.m_Materials.size()), "a primitive's material");

		for (const render::MeshLOD& lod : primitive.m_Lods)
		{
			const u64 end = u64{ lod.m_FirstIndex } + lod.m_IndexCount;
			FUZZ_REQUIRE(end <= primitive.m_LodIndices.size(), "a level of detail lies outside its indices");
		}
	}

	for (const render::ModelMaterial& modelMaterial : model.m_Materials)
	{
		for (const auto slotMember : TEXTURE_SLOTS)
		{
			const render::ModelTextureSlot& slot = modelMaterial.*slotMember;
			FUZZ_REQUIRE(IsIndexOrNone(slot.m_Image, model.m_Images.size()), "a texture's image");
			FUZZ_REQUIRE(IsIndexOrNone(slot.m_Sampler, model.m_Samplers.size()), "a texture's sampler");
		}
	}

	for (const render::ModelInstance& instance : model.m_Instances)
	{
		FUZZ_REQUIRE(instance.m_Primitive < model.m_Primitives.size(), "an instance's primitive");
		FUZZ_REQUIRE(IsIndexOrNone(instance.m_Node, model.m_Nodes.size()), "an instance's node");
		FUZZ_REQUIRE(IsIndexOrNone(instance.m_Material, model.m_Materials.size()), "an instance's material");
	}

	for (const render::ModelNode& node : model.m_Nodes)
	{
		FUZZ_REQUIRE(IsIndexOrNone(node.m_Parent, model.m_Nodes.size()), "a node's parent");
	}

	return 0;
}
