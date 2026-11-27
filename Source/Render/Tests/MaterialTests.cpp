// Source/Render/Tests/MaterialTests.cpp
// Host-free tests of the glTF material gaps: alpha modes, KHR_texture_transform, samplers, UV set 1, the KHR material
// extensions, the GPU constants a material packs into, parallel image decoding and mip chains. The glTF files are written out
// in this source (a 3-vertex buffer and two 2 x 2 PNGs embedded as data URIs); nothing is downloaded.
#include <cmath>
#include <cstring>
#include <string>
#include <vector>

#include "doctest/doctest.h"

#include "Jobs/JobSystem.h"
#include "Render/GltfImport.h"
#include "Render/ModelAsset.h"
#include "Render/PbrConstants.h"

using namespace render;

namespace
{
	bool Near(f32 a, f32 b, f32 tolerance = 1e-5f)
	{
		return std::fabs(a - b) <= tolerance;
	}

	std::string Base64(const std::vector<u8>& bytes)
	{
		static const char ALPHABET[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
		std::string text;
		for (size_t i = 0; i < bytes.size(); i += 3)
		{
			const u32 chunk = (static_cast<u32>(bytes[i]) << 16) |
				(i + 1 < bytes.size() ? static_cast<u32>(bytes[i + 1]) << 8 : 0u) |
				(i + 2 < bytes.size() ? static_cast<u32>(bytes[i + 2]) : 0u);
			text += ALPHABET[(chunk >> 18) & 63];
			text += ALPHABET[(chunk >> 12) & 63];
			text += i + 1 < bytes.size() ? ALPHABET[(chunk >> 6) & 63] : '=';
			text += i + 2 < bytes.size() ? ALPHABET[chunk & 63] : '=';
		}
		return text;
	}

	// A 2 x 2 RGBA PNG (red, green / blue, half-transparent white).
	const char* const PNG_2X2_DATA_URI =
		"data:image/png;base64,iVBORw0KGgoAAAANSUhEUgAAAAIAAAACCAYAAABytg0kAAAAE0lEQVR4nGP4z8DwHwyBNAg0AABJSQl4KKDbdwAAAABJRU5ErkJggg==";

	// One triangle with two UV sets: positions, TEXCOORD_0 (u, v), TEXCOORD_1 (v, u of the first set), u16 indices.
	std::string BufferUri()
	{
		const f32 positions[9] = { 0, 0, 0, 1, 0, 0, 0, 1, 0 };
		const f32 uv0[6] = { 0, 0, 1, 0, 0, 1 };
		const f32 uv1[6] = { 0.25f, 0.5f, 0.75f, 0.5f, 0.25f, 1.0f };
		const u16 indices[4] = { 0, 1, 2, 0 };
		std::vector<u8> bytes(36 + 24 + 24 + 8);
		std::memcpy(bytes.data(), positions, 36);
		std::memcpy(bytes.data() + 36, uv0, 24);
		std::memcpy(bytes.data() + 60, uv1, 24);
		std::memcpy(bytes.data() + 84, indices, 8);
		return "data:application/octet-stream;base64," + Base64(bytes);
	}

	// Three primitives of one mesh, one material each: 0 plain, 1 alpha mask with a texture transform on UV set 1 and a sampler,
	// 2 alpha blend with the KHR material extensions (and one the renderer does not draw: transmission).
	std::string MaterialsGltf()
	{
		std::string text = R"({
  "asset": { "version": "2.0" },
  "extensionsUsed": [ "KHR_texture_transform", "KHR_materials_emissive_strength", "KHR_materials_ior", "KHR_materials_specular", "KHR_materials_clearcoat", "KHR_materials_transmission" ],
  "scene": 0,
  "scenes": [ { "nodes": [ 0 ] } ],
  "nodes": [ { "mesh": 0 } ],
  "meshes": [ { "primitives": [
    { "attributes": { "POSITION": 0, "TEXCOORD_0": 1, "TEXCOORD_1": 2 }, "indices": 3, "material": 0 },
    { "attributes": { "POSITION": 0, "TEXCOORD_0": 1, "TEXCOORD_1": 2 }, "indices": 3, "material": 1 },
    { "attributes": { "POSITION": 0, "TEXCOORD_0": 1 }, "indices": 3, "material": 2 } ] } ],
  "samplers": [
    { "magFilter": 9728, "minFilter": 9985, "wrapS": 33648, "wrapT": 33071 },
    { "magFilter": 9729, "minFilter": 9728, "wrapS": 10497, "wrapT": 33648 } ],
  "images": [ { "uri": ")";
		text += PNG_2X2_DATA_URI;
		text += R"(" }, { "uri": ")";
		text += PNG_2X2_DATA_URI;
		text += R"(" } ],
  "textures": [ { "source": 0, "sampler": 0 }, { "source": 1, "sampler": 1 } ],
  "materials": [
    { "name": "plain" },
    { "name": "cutout", "alphaMode": "MASK", "alphaCutoff": 0.3, "doubleSided": true,
      "pbrMetallicRoughness": { "baseColorTexture": { "index": 0, "texCoord": 0, "extensions": { "KHR_texture_transform": {
        "offset": [ 0.1, 0.2 ], "rotation": 0.5, "scale": [ 2, 3 ], "texCoord": 1 } } } } },
    { "name": "glass", "alphaMode": "BLEND", "emissiveFactor": [ 0.5, 0.25, 0 ],
      "pbrMetallicRoughness": { "baseColorFactor": [ 0.2, 0.4, 0.6, 0.4 ] },
      "extensions": {
        "KHR_materials_emissive_strength": { "emissiveStrength": 3.0 },
        "KHR_materials_ior": { "ior": 1.33 },
        "KHR_materials_specular": { "specularFactor": 0.5, "specularColorFactor": [ 0.9, 0.8, 0.7 ], "specularTexture": { "index": 1 } },
        "KHR_materials_clearcoat": { "clearcoatFactor": 0.8, "clearcoatRoughnessFactor": 0.1, "clearcoatNormalTexture": { "index": 1, "scale": 0.7 } },
        "KHR_materials_transmission": { "transmissionFactor": 0.5 } } } ],
  "buffers": [ { "byteLength": 92, "uri": ")";
		text += BufferUri();
		text += R"(" } ],
  "bufferViews": [
    { "buffer": 0, "byteOffset": 0, "byteLength": 36 },
    { "buffer": 0, "byteOffset": 36, "byteLength": 24 },
    { "buffer": 0, "byteOffset": 60, "byteLength": 24 },
    { "buffer": 0, "byteOffset": 84, "byteLength": 6 } ],
  "accessors": [
    { "bufferView": 0, "componentType": 5126, "count": 3, "type": "VEC3", "min": [ 0, 0, 0 ], "max": [ 1, 1, 0 ] },
    { "bufferView": 1, "componentType": 5126, "count": 3, "type": "VEC2" },
    { "bufferView": 2, "componentType": 5126, "count": 3, "type": "VEC2" },
    { "bufferView": 3, "componentType": 5123, "count": 3, "type": "SCALAR" } ]
})";
		return text;
	}

	bool ImportText(
		const std::string& text,
		ModelAsset& model,
		GltfReport& report,
		const GltfImportOptions& options = {}
	)
	{
		return ImportGltfMemory(reinterpret_cast<const u8*>(text.data()), text.size(), "", model, report, options);
	}

	bool HasWarning(const GltfReport& report, const char* part)
	{
		for (const std::string& warning : report.m_Warnings)
		{
			if (warning.find(part) != std::string::npos)
			{
				return true;
			}
		}
		return false;
	}
} // namespace

TEST_CASE("ImportReadsAlphaModes")
{
	ModelAsset model;
	GltfReport report;
	REQUIRE(ImportText(MaterialsGltf(), model, report));
	REQUIRE(model.m_Materials.size() == 3);
	CHECK(model.m_Materials[0].m_AlphaMode == AlphaMode::OPAQUE_SURFACE);
	CHECK((model.m_Materials[1].m_AlphaMode == AlphaMode::MASK && Near(model.m_Materials[1].m_AlphaCutoff, 0.3f)));
	CHECK((model.m_Materials[2].m_AlphaMode == AlphaMode::BLEND && Near(model.m_Materials[2].m_BaseColor[3], 0.4f)));
	CHECK((model.m_Materials[1].m_IsDoubleSided && !model.m_Materials[0].m_IsDoubleSided));
}

TEST_CASE("ImportReadsTextureTransformSamplersAndSecondUvSet")
{
	ModelAsset model;
	GltfReport report;
	REQUIRE(ImportText(MaterialsGltf(), model, report));
	const ModelTextureSlot& slot = model.m_Materials[1].m_BaseColorTexture;
	CHECK((slot.m_Image == 0 && slot.m_Sampler == 0));
	CHECK(slot.m_TexCoord == 1); // the transform's texCoord overrides the material's texCoord 0
	CHECK((Near(slot.m_Offset[0], 0.1f) && Near(slot.m_Offset[1], 0.2f) && Near(slot.m_Rotation, 0.5f)));
	CHECK((Near(slot.m_Scale[0], 2.0f) && Near(slot.m_Scale[1], 3.0f)));
	CHECK(model.m_Images[0].m_IsSrgb); // used as base colour

	REQUIRE(model.m_Samplers.size() == 2);
	const ModelSampler& mirrored = model.m_Samplers[0];
	CHECK((mirrored.m_WrapU == SamplerWrap::MIRRORED_REPEAT && mirrored.m_WrapV == SamplerWrap::CLAMP_TO_EDGE));
	CHECK((mirrored.m_MagFilter == SamplerFilter::NEAREST && mirrored.m_MinFilter == SamplerFilter::LINEAR));
	CHECK((mirrored.m_MipFilter == SamplerFilter::NEAREST && mirrored.m_UsesMips)); // LINEAR_MIPMAP_NEAREST
	const ModelSampler& plain = model.m_Samplers[1];
	CHECK((plain.m_WrapU == SamplerWrap::REPEAT && plain.m_WrapV == SamplerWrap::MIRRORED_REPEAT));
	CHECK((plain.m_MinFilter == SamplerFilter::NEAREST && !plain.m_UsesMips)); // NEAREST: level 0 only

	// TEXCOORD_1 arrives on the primitives that have it, empty on the one that does not.
	REQUIRE(model.m_Primitives.size() == 3);
	REQUIRE(model.m_Primitives[0].m_SecondUv.size() == 6);
	CHECK((Near(model.m_Primitives[0].m_SecondUv[0], 0.25f) && Near(model.m_Primitives[0].m_SecondUv[5], 1.0f)));
	CHECK(model.m_Primitives[2].m_SecondUv.empty());
}

TEST_CASE("TextureTransformMatrixFollowsTheSpecification")
{
	ModelTextureSlot slot;
	f32 matrix[6];
	TextureTransformMatrix(slot, matrix); // identity
	CHECK((Near(matrix[0], 1.0f) && Near(matrix[1], 0.0f) && Near(matrix[2], 0.0f)));
	CHECK((Near(matrix[3], 0.0f) && Near(matrix[4], 1.0f) && Near(matrix[5], 0.0f)));
	// KHR_texture_transform: uv' = T * R * S * uv with R = [cos sin; -sin cos]. A quarter turn maps (1, 0) to (0, -1), then the
	// offset is added; the scale applies first.
	slot.m_Rotation = 1.57079633f;
	slot.m_Scale[0] = 2.0f;
	slot.m_Scale[1] = 3.0f;
	slot.m_Offset[0] = 0.5f;
	slot.m_Offset[1] = 0.25f;
	TextureTransformMatrix(slot, matrix);
	const f32 u = 1.0f;
	const f32 v = 0.0f;
	CHECK(Near(matrix[0] * u + matrix[1] * v + matrix[2], 0.5f, 1e-4f));
	CHECK(Near(matrix[3] * u + matrix[4] * v + matrix[5], 0.25f - 2.0f, 1e-4f)); // scaled to (2, 0), rotated to (0, -2)
}

TEST_CASE("ImportReadsMaterialExtensions")
{
	ModelAsset model;
	GltfReport report;
	REQUIRE(ImportText(MaterialsGltf(), model, report));
	const ModelMaterial& glass = model.m_Materials[2];
	CHECK((Near(glass.m_EmissiveStrength, 3.0f) && Near(glass.m_Ior, 1.33f)));
	CHECK((Near(glass.m_SpecularFactor, 0.5f) && Near(glass.m_SpecularColor[1], 0.8f)));
	CHECK(glass.m_SpecularTexture.m_Image == 1);
	CHECK((Near(glass.m_ClearcoatFactor, 0.8f) && Near(glass.m_ClearcoatRoughness, 0.1f)));
	CHECK((glass.m_ClearcoatNormalTexture.m_Image == 1 && Near(glass.m_ClearcoatNormalScale, 0.7f)));
	// Defaults of a material without the extensions.
	const ModelMaterial& plain = model.m_Materials[0];
	CHECK((Near(plain.m_Ior, DEFAULT_IOR) && Near(plain.m_EmissiveStrength, 1.0f) && plain.m_ClearcoatFactor == 0.0f));
	CHECK((Near(plain.m_SpecularFactor, 1.0f) && Near(plain.m_SpecularColor[0], 1.0f)));
	// Transmission is not drawn: the importer says so.
	CHECK(HasWarning(report, "KHR_materials_transmission"));
}

TEST_CASE("PackedConstantsCarryTheMaterial")
{
	ModelAsset model;
	GltfReport report;
	REQUIRE(ImportText(MaterialsGltf(), model, report));
	const PbrMaterialConstants plain = PackPbrMaterial(model.m_Materials[0]);
	CHECK(Near(plain.m_Dielectric[0], 0.04f, 1e-6f)); // IOR 1.5
	CHECK((plain.m_EmissiveCutoff[3] == NO_ALPHA_TEST && plain.m_Dielectric[2] == 0.0f));
	const PbrMaterialConstants cutout = PackPbrMaterial(model.m_Materials[1]);
	CHECK((Near(cutout.m_EmissiveCutoff[3], 0.3f) && cutout.m_Dielectric[2] == 0.0f));
	// Slot 0 is the base colour: matrix rows, then translation and the UV set flag.
	CHECK
	(
		(Near(cutout.m_UvTransform[0][0], std::cos(0.5f) * 2.0f) &&
		 Near(cutout.m_UvTransform[0][1], std::sin(0.5f) * 3.0f))
	);
	CHECK
	(
		(Near(cutout.m_UvTransform[1][0], 0.1f) && Near(cutout.m_UvTransform[1][1], 0.2f) &&
		 cutout.m_UvTransform[1][2] == 1.0f)
	);
	CHECK(plain.m_UvTransform[1][2] == 0.0f); // UV set 0
	const PbrMaterialConstants glass = PackPbrMaterial(model.m_Materials[2]);
	CHECK((Near(glass.m_Dielectric[0], DielectricF0FromIor(1.33f)) && Near(glass.m_Dielectric[1], 0.5f)));
	CHECK((glass.m_Dielectric[2] == 1.0f && glass.m_EmissiveCutoff[3] == NO_ALPHA_TEST)); // blended, not tested
	CHECK((Near(glass.m_EmissiveCutoff[0], 1.5f) && Near(glass.m_EmissiveCutoff[1], 0.75f))); // factor x strength 3
	CHECK((Near(glass.m_SpecularColor[2], 0.7f) && Near(glass.m_Clearcoat[0], 0.8f) && Near(glass.m_Clearcoat[2], 0.7f))
	);
	// The register of each texture slot: core slots keep t0..t4, the environment owns t5..t7, extensions follow.
	CHECK((PbrRegisterOfSlot(PBR_SLOT_EMISSIVE) == 4 && PbrRegisterOfSlot(PBR_SLOT_SPECULAR) == 8));
	CHECK((PbrRegisterOfSlot(PBR_SLOT_CLEARCOAT_NORMAL) == 12 && PBR_MODEL_SAMPLER_COUNT == 13));
}

TEST_CASE("DielectricReflectanceFromIor")
{
	CHECK(Near(DielectricF0FromIor(1.5f), 0.04f, 1e-6f));
	CHECK(Near(DielectricF0FromIor(1.0f), 0.0f));
	CHECK(DielectricF0FromIor(2.4f) > 0.16f); // diamond-like
}

TEST_CASE("ParallelImageDecodingGivesTheSameModel")
{
	jobs::JobSystem jobSystem({ .m_WorkerThreadCount = 2 });
	ModelAsset serial;
	ModelAsset parallel;
	GltfReport serialReport;
	GltfReport parallelReport;
	REQUIRE(ImportText(MaterialsGltf(), serial, serialReport));
	REQUIRE(ImportText(MaterialsGltf(), parallel, parallelReport, { .m_Jobs = &jobSystem }));
	REQUIRE((serial.m_Images.size() == 2 && parallel.m_Images.size() == 2));
	for (size_t i = 0; i < serial.m_Images.size(); ++i)
	{
		CHECK((serial.m_Images[i].m_Width == 2 && serial.m_Images[i].m_Rgba.size() == 16));
		CHECK(serial.m_Images[i].m_Rgba == parallel.m_Images[i].m_Rgba);
		CHECK(serial.m_Images[i].m_IsSrgb == parallel.m_Images[i].m_IsSrgb);
	}
	CHECK(serialReport.m_Warnings == parallelReport.m_Warnings);
	// The decoded pixels are the PNG's: red, green / blue, half-transparent white.
	CHECK((serial.m_Images[0].m_Rgba[0] == 255 && serial.m_Images[0].m_Rgba[1] == 0));
	CHECK((serial.m_Images[0].m_Rgba[7] == 255 && serial.m_Images[0].m_Rgba[15] == 128));
}

TEST_CASE("MipChainsAverageSrgbColourInLinearLight")
{
	// Two black and two white texels, with the same values in alpha.
	ModelImage checker;
	checker.m_Width = 2;
	checker.m_Height = 2;
	checker.m_Rgba = { 0, 0, 0, 0, 255, 255, 255, 255, 255, 255, 255, 255, 0, 0, 0, 0 };
	checker.m_IsSrgb = true;
	const ImageMipChain srgb = BuildImageMipChain(checker);
	REQUIRE(srgb.m_Levels.size() == 2);
	// Half of the light is 188 in sRGB; alpha is not colour and stays the plain mean.
	CHECK((srgb.m_Levels[1][0] == 188 && srgb.m_Levels[1][1] == 188 && srgb.m_Levels[1][2] == 188));
	CHECK(srgb.m_Levels[1][3] == 128);

	checker.m_IsSrgb = false;
	const ImageMipChain stored = BuildImageMipChain(checker);
	REQUIRE(stored.m_Levels.size() == 2);
	CHECK((stored.m_Levels[1][0] == 128 && stored.m_Levels[1][3] == 128));
}

TEST_CASE("MipChainsHalveDownToOnePixelAndAreIdenticalWithJobs")
{
	ModelImage image;
	image.m_Width = 4;
	image.m_Height = 2;
	image.m_Rgba.resize(4 * 2 * 4);
	for (size_t i = 0; i < image.m_Rgba.size(); ++i)
	{
		image.m_Rgba[i] = static_cast<u8>(i * 8);
	}

	const ImageMipChain serial = BuildImageMipChain(image);
	REQUIRE(serial.m_Levels.size() == 3); // 4 x 2, 2 x 1, 1 x 1
	CHECK((serial.m_Widths[1] == 2 && serial.m_Heights[1] == 1 && serial.m_Widths[2] == 1));
	// Level 1 pixel 0 is the rounded mean of the four source pixels (0,0) (1,0) (0,1) (1,1) per channel.
	const std::vector<u8>& level0 = serial.m_Levels[0];
	const u32 expected = (level0[0] + level0[4] + level0[16] + level0[20] + 2) / 4;
	CHECK(serial.m_Levels[1][0] == expected);
	// Level 0 is the image itself, and level 2 is made from level 1 (2 x 1: the edge row is read twice).
	CHECK(level0 == image.m_Rgba);
	const std::vector<u8>& level1 = serial.m_Levels[1];
	const u32 expectedLast = (2u * level1[0] + 2u * level1[4] + 2) / 4;
	CHECK(serial.m_Levels[2][0] == expectedLast);
	CHECK(BuildImageMipChain(ModelImage{}).m_Levels.empty()); // an image that did not decode has an empty chain

	// Tall enough that level 1 is filtered by several jobs, with an odd width and height.
	ModelImage tall;
	tall.m_Width = 5;
	tall.m_Height = MIP_ROWS_PER_JOB * 8 + 3;
	tall.m_Rgba.resize(static_cast<size_t>(tall.m_Width) * tall.m_Height * 4);
	for (size_t i = 0; i < tall.m_Rgba.size(); ++i)
	{
		tall.m_Rgba[i] = static_cast<u8>(i * 7 + i / 31);
	}
	jobs::JobSystem jobSystem({ .m_WorkerThreadCount = 2 });
	const ImageMipChain tallSerial = BuildImageMipChain(tall);
	const ImageMipChain tallParallel = BuildImageMipChain(tall, &jobSystem);
	CHECK(tallSerial.m_Levels == tallParallel.m_Levels);
	CHECK(tallSerial.m_Widths == tallParallel.m_Widths);
	CHECK(tallSerial.m_Heights == tallParallel.m_Heights);
	// The last pixel of level 1 (a row of the last job), from its four source pixels.
	REQUIRE(tallParallel.m_Levels.size() > 1);
	const u32 lastX = tall.m_Width / 2 - 1;
	const u32 lastY = tall.m_Height / 2 - 1;
	const size_t upperLeft = (static_cast<size_t>(lastY * 2) * tall.m_Width + lastX * 2) * 4;
	const size_t lowerLeft = upperLeft + static_cast<size_t>(tall.m_Width) * 4;
	const u32 expectedTall = (tall.m_Rgba[upperLeft] + tall.m_Rgba[upperLeft + 4] + tall.m_Rgba[lowerLeft] +
		tall.m_Rgba[lowerLeft + 4] + 2u) / 4;
	const size_t lastPixel = (static_cast<size_t>(lastY) * (tall.m_Width / 2) + lastX) * 4;
	CHECK(tallParallel.m_Levels[1][lastPixel] == expectedTall);
}

TEST_CASE("ModelVertexStreamsStoreOnlyTheAttributesAPrimitiveHas")
{
	// Three primitives: no optional attribute (3 vertices); UV set 1 and a tangent array of the wrong size, which counts as
	// none (2 vertices); both (4 vertices). Every float is distinct, so a wrong offset reads a wrong value.
	constexpr u32 PRIMITIVE_COUNT = 3;
	const u32 vertexCounts[PRIMITIVE_COUNT] = { 3, 2, 4 };
	ModelAsset model;
	f32 value = 1.0f;
	for (const u32 vertexCount : vertexCounts)
	{
		ModelPrimitive primitive;
		primitive.m_Mesh.m_Vertices.resize(vertexCount);
		for (Vertex& vertex : primitive.m_Mesh.m_Vertices)
		{
			vertex.m_Position[0] = value++;
		}
		model.m_Primitives.push_back(primitive);
	}
	for (u32 i = 0; i < vertexCounts[1] * MODEL_SECOND_UV_FLOATS; ++i)
	{
		model.m_Primitives[1].m_SecondUv.push_back(value++);
	}
	model.m_Primitives[1].m_Tangents.assign(MODEL_TANGENT_FLOATS, value++);
	for (u32 i = 0; i < vertexCounts[2] * MODEL_SECOND_UV_FLOATS; ++i)
	{
		model.m_Primitives[2].m_SecondUv.push_back(value++);
	}
	for (u32 i = 0; i < vertexCounts[2] * MODEL_TANGENT_FLOATS; ++i)
	{
		model.m_Primitives[2].m_Tangents.push_back(value++);
	}

	const ModelVertexStreams streams = BuildModelVertexStreams(model);
	REQUIRE(streams.m_Slices.size() == PRIMITIVE_COUNT);
	CHECK(streams.m_Vertices.size() == 9);
	CHECK(streams.m_SecondUvs.size() == (2 + 4) * MODEL_SECOND_UV_FLOATS);
	CHECK(streams.m_Tangents.size() == 4 * MODEL_TANGENT_FLOATS);
	// The largest need of a primitive without an attribute: the 3 tangents of the first one, 16 bytes each.
	CHECK(streams.m_ZeroStreamBytes == 48);
	const PrimitiveStreamSlice& second = streams.m_Slices[1];
	const PrimitiveStreamSlice& third = streams.m_Slices[2];
	CHECK((!streams.m_Slices[0].m_HasSecondUv && !streams.m_Slices[0].m_HasTangents));
	CHECK((second.m_HasSecondUv && !second.m_HasTangents && third.m_HasSecondUv && third.m_HasTangents));
	CHECK((second.m_VertexOffset == 3 * sizeof(Vertex) && third.m_VertexOffset == 5 * sizeof(Vertex)));
	CHECK((second.m_SecondUvOffset == 0 && third.m_SecondUvOffset == 2 * MODEL_SECOND_UV_FLOATS * sizeof(f32)));
	CHECK((second.m_TangentOffset == 0 && third.m_TangentOffset == 0));

	// What a draw reads at each primitive's offsets is the primitive's own data; a missing attribute stays inside the zeros.
	for (u32 p = 0; p < PRIMITIVE_COUNT; ++p)
	{
		const ModelPrimitive& primitive = model.m_Primitives[p];
		const PrimitiveStreamSlice& slice = streams.m_Slices[p];
		const size_t firstVertex = slice.m_VertexOffset / sizeof(Vertex);
		for (u32 v = 0; v < vertexCounts[p]; ++v)
		{
			CHECK(streams.m_Vertices[firstVertex + v].m_Position[0] == primitive.m_Mesh.m_Vertices[v].m_Position[0]);
		}
		if (slice.m_HasSecondUv)
		{
			const size_t first = slice.m_SecondUvOffset / sizeof(f32);
			for (size_t i = 0; i < primitive.m_SecondUv.size(); ++i)
			{
				CHECK(streams.m_SecondUvs[first + i] == primitive.m_SecondUv[i]);
			}
		}
		else
		{
			CHECK(slice.m_SecondUvOffset == 0);
			CHECK(vertexCounts[p] * MODEL_SECOND_UV_FLOATS * sizeof(f32) <= streams.m_ZeroStreamBytes);
		}
		if (slice.m_HasTangents)
		{
			const size_t first = slice.m_TangentOffset / sizeof(f32);
			for (size_t i = 0; i < primitive.m_Tangents.size(); ++i)
			{
				CHECK(streams.m_Tangents[first + i] == primitive.m_Tangents[i]);
			}
		}
		else
		{
			CHECK(slice.m_TangentOffset == 0);
			CHECK(vertexCounts[p] * MODEL_TANGENT_FLOATS * sizeof(f32) <= streams.m_ZeroStreamBytes);
		}
	}

	// A primitive with both attributes needs no zeros.
	model.m_Primitives.erase(model.m_Primitives.begin(), model.m_Primitives.begin() + 2);
	const ModelVertexStreams complete = BuildModelVertexStreams(model);
	CHECK(complete.m_ZeroStreamBytes == 0);
	CHECK(complete.m_Tangents == model.m_Primitives[0].m_Tangents);
}

TEST_CASE("BlendedDrawsSortBackToFront")
{
	// Centres at z = 5, 1, 3, 3 seen from the origin: farthest first, the two equal ones keep their order.
	const std::vector<core::Vec3> centers = { { 0, 0, 5 }, { 0, 0, 1 }, { 0, 0, 3 }, { 0, 0, -3 } };
	std::vector<u32> order = { 1, 3, 2, 0 };
	std::vector<u32> mergeScratch;
	SortBackToFront(order, centers, { 0, 0, 0 }, mergeScratch);
	CHECK((order == std::vector<u32>{ 0, 3, 2, 1 }));
	// From the other side the order flips.
	order = { 0, 1, 2, 3 };
	SortBackToFront(order, centers, { 0, 0, 10 }, mergeScratch);
	CHECK((order.front() == 3 && order.back() == 0));
}

TEST_CASE("SceneBuildersMakeBlendedMaskedAndTransformedMaterials")
{
	const ModelAsset alpha = MakeAlphaBlendModel();
	u32 blended = 0;
	u32 masked = 0;
	for (const ModelInstance& instance : alpha.m_Instances)
	{
		const AlphaMode mode = alpha.m_Materials[instance.m_Material].m_AlphaMode;
		blended += mode == AlphaMode::BLEND ? 1u : 0u;
		masked += mode == AlphaMode::MASK ? 1u : 0u;
	}
	CHECK((blended == 3 && masked == 1));
	const ModelAsset coat = MakeClearcoatTransformModel();
	u32 coated = 0;
	u32 usingSecondSet = 0;
	for (const ModelMaterial& material : coat.m_Materials)
	{
		coated += material.m_ClearcoatFactor > 0.0f ? 1u : 0u;
		usingSecondSet += material.m_BaseColorTexture.m_TexCoord == 1 ? 1u : 0u;
	}
	CHECK((coated == 4 && usingSecondSet == 1));
}

#include "Reflect/Json.h"
#include "Reflect/Registry.h"

REFLECT_DECLARE_MODULE(prismlab_render_core);

// The material structs are reflected (metagen): the inspector reads their fields and they serialise to JSON.
TEST_CASE("MaterialStructsAreReflectedAndSerialise")
{
	reflect::Registry registry = reflect::MakeRegistry();
	REFLECT_MODULE_FUNCTION(prismlab_render_core)(registry);
	std::string errors;
	const bool isFinalized = reflect::FinalizeRegistry(registry, &errors);
	CHECK_MESSAGE(isFinalized, errors.c_str());
	REQUIRE(isFinalized);
	const reflect::TypeInfo* materialType = reflect::TypeOf<ModelMaterial>(registry);
	const reflect::TypeInfo* slotType = reflect::TypeOf<ModelTextureSlot>(registry);
	const reflect::TypeInfo* samplerType = reflect::TypeOf<ModelSampler>(registry);
	REQUIRE((materialType != nullptr && slotType != nullptr && samplerType != nullptr));
	CHECK(reflect::FindField(*materialType, "m_ClearcoatFactor") != nullptr);
	CHECK(reflect::FindField(*slotType, "m_Rotation") != nullptr);

	ModelMaterial material;
	material.m_Name = "coated";
	material.m_AlphaMode = AlphaMode::BLEND;
	material.m_ClearcoatFactor = 0.6f;
	material.m_Ior = 1.7f;
	material.m_BaseColorTexture.m_Image = 3;
	material.m_BaseColorTexture.m_Rotation = 0.25f;
	material.m_BaseColorTexture.m_Scale[1] = 4.0f;
	std::string text;
	reflect::WriteJson(text, &material, *materialType);
	ModelMaterial back;
	REQUIRE(reflect::ReadJson(text, &back, *materialType).m_IsOk);
	CHECK((back.m_Name == "coated" && back.m_AlphaMode == AlphaMode::BLEND));
	CHECK((back.m_ClearcoatFactor == 0.6f && back.m_Ior == 1.7f));
	CHECK
	(
		(back.m_BaseColorTexture.m_Image == 3 && back.m_BaseColorTexture.m_Rotation == 0.25f &&
		 back.m_BaseColorTexture.m_Scale[1] == 4.0f)
	);

	ModelSampler sampler;
	sampler.m_WrapU = SamplerWrap::CLAMP_TO_EDGE;
	sampler.m_UsesMips = false;
	reflect::WriteJson(text, &sampler, *samplerType);
	ModelSampler samplerBack;
	REQUIRE(reflect::ReadJson(text, &samplerBack, *samplerType).m_IsOk);
	CHECK((samplerBack.m_WrapU == SamplerWrap::CLAMP_TO_EDGE && !samplerBack.m_UsesMips));
}
