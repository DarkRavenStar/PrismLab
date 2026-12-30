// Source/Render/Tests/MaterialTests.cpp
// Host-free tests of glTF material features: alpha modes, KHR_texture_transform, samplers, UV set 1, the KHR material
// extensions, the GPU constants a material packs into, parallel image decoding and mip chains. The glTF files are written out
// in this source (a 3-vertex buffer and two 2 x 2 PNGs embedded as data URIs); nothing is downloaded.

#include <algorithm>
#include <bit>
#include <cmath>
#include <cstring>
#include <limits>
#include <numbers>
#include <random>
#include <string>
#include <vector>

#include "doctest/doctest.h"

#include "Core/Arena.h"
#include "Core/HalfFloat.h"
#include "Core/TrackingAllocator.h"
#include "Jobs/JobSystem.h"
#include "Reflect/JSON.h"
#include "Reflect/Registry.h"
#include "Render/GLTFImport.h"
#include "Render/IBL.h"
#include "Render/ModelAsset.h"
#include "Render/PBRConstants.h"
#include "Render/PackedVertex.h"

REFLECT_DECLARE_MODULE(prismlab_render_core);

namespace
{
	bool Near(f32 a, f32 b, f32 tolerance = 1e-5f)
	{
		return std::fabs(a - b) <= tolerance;
	}

	// The angle between two directions of any length, in 64 bits: the arc cosine of a 32-bit dot product cannot tell angles
	// of a few hundredths of a degree apart.
	f64 AngleInDegrees(core::Vec3 a, core::Vec3 b)
	{
		const f64 first[3] = { a.x, a.y, a.z };
		const f64 second[3] = { b.x, b.y, b.z };
		const f64 cross[3] =
		{
			first[1] * second[2] - first[2] * second[1],
			first[2] * second[0] - first[0] * second[2],
			first[0] * second[1] - first[1] * second[0],
		};

		const f64 sine = std::sqrt(cross[0] * cross[0] + cross[1] * cross[1] + cross[2] * cross[2]);
		const f64 cosine = first[0] * second[0] + first[1] * second[1] + first[2] * second[2];

		return std::atan2(sine, cosine) * (180.0 / std::numbers::pi);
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
		"data:image/png;base64,iVBORw0KGgoAAAANSUhEUgAAAAIAAAACCAYAAABytg0kAAAAE0lEQVR4nGP4z8DwHwyBNAg0AABJS"
		"Ql4KKDbdwAAAABJRU5ErkJggg==";

	// One triangle with two UV sets: positions, TEXCOORD_0 (u, v), TEXCOORD_1 (v, u of the first set), u16 indices.
	std::string BufferURI()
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

	// Three primitives of one mesh, one material each: 0 plain, 1 alpha mask with a texture transform on UV set 1 and a
	// sampler,
	// 2 alpha blend with the KHR material extensions, transmission and volume included.
	std::string MaterialsGLTF()
	{
		std::string text = R"({
  "asset": { "version": "2.0" },
  "extensionsUsed": [ "KHR_texture_transform", "KHR_materials_emissive_strength", "KHR_materials_ior",
	  "KHR_materials_specular", "KHR_materials_clearcoat", "KHR_materials_transmission", "KHR_materials_volume" ],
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
        "KHR_materials_specular": { "specularFactor": 0.5, "specularColorFactor": [ 0.9, 0.8, 0.7 ], "specularTexture": {
	        "index": 1 } },
        "KHR_materials_clearcoat": { "clearcoatFactor": 0.8, "clearcoatRoughnessFactor": 0.1, "clearcoatNormalTexture": {
	        "index": 1, "scale": 0.7 } },
        "KHR_materials_transmission": { "transmissionFactor": 0.5, "transmissionTexture": { "index": 1 } },
        "KHR_materials_volume": { "thicknessFactor": 0.4, "thicknessTexture": { "index": 1 }, "attenuationDistance": 2.0,
	        "attenuationColor": [ 0.9, 0.5, 0.1 ] } } } ],
  "buffers": [ { "byteLength": 92, "uri": ")";
		text += BufferURI();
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

	bool ImportText
	(
		const std::string& text,
		render::ModelAsset& model,
		render::GLTFReport& report,
		const render::GLTFImportOptions& options = {}
	)
	{
		return render::ImportGLTFMemory(reinterpret_cast<const u8*>(text.data()), text.size(), "", model, report, options);
	}

	bool HasWarning(const render::GLTFReport& report, const char* part)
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
	render::ModelAsset model;
	render::GLTFReport report;
	REQUIRE(ImportText(MaterialsGLTF(), model, report));
	REQUIRE(model.m_Materials.size() == 3);
	CHECK(model.m_Materials[0].m_AlphaMode == render::AlphaMode::OPAQUE_SURFACE);
	CHECK((model.m_Materials[1].m_AlphaMode == render::AlphaMode::MASK &&
		Near(model.m_Materials[1].m_AlphaCutoff, 0.3f)));

	CHECK((model.m_Materials[2].m_AlphaMode == render::AlphaMode::BLEND &&
		Near(model.m_Materials[2].m_BaseColor[3], 0.4f)));

	CHECK((model.m_Materials[1].m_IsDoubleSided && !model.m_Materials[0].m_IsDoubleSided));
}

TEST_CASE("SamplerNumbersThatNameNoModeAreReadAsTheDefault")
{
	std::string text = MaterialsGLTF();
	const std::string stated = R"({ "magFilter": 9728, "minFilter": 9985, "wrapS": 33648, "wrapT": 33071 })";
	const std::string unnamed = R"({ "magFilter": 98238, "minFilter": 98238, "wrapS": 98238, "wrapT": -5 })";
	const size_t position = text.find(stated);
	REQUIRE(position != std::string::npos);
	text.replace(position, stated.size(), unnamed);

	render::ModelAsset model;
	render::GLTFReport report;
	REQUIRE(ImportText(text, model, report));
	REQUIRE(model.m_Samplers.size() == 2);
	const render::ModelSampler& sampler = model.m_Samplers[0];
	CHECK((sampler.m_WrapU == render::SamplerWrap::REPEAT && sampler.m_WrapV == render::SamplerWrap::REPEAT));
	CHECK
	(
		(sampler.m_MagFilter == render::SamplerFilter::LINEAR &&
			sampler.m_MinFilter == render::SamplerFilter::LINEAR &&
			sampler.m_UsesMips)
	);
}

TEST_CASE("ImportReadsTextureTransformSamplersAndSecondUvSet")
{
	render::ModelAsset model;
	render::GLTFReport report;
	REQUIRE(ImportText(MaterialsGLTF(), model, report));
	const render::ModelTextureSlot& slot = model.m_Materials[1].m_BaseColorTexture;
	CHECK((slot.m_Image == 0 && slot.m_Sampler == 0));
	CHECK(slot.m_TexCoord == 1); // the transform's texCoord overrides the material's texCoord 0
	CHECK((Near(slot.m_Offset[0], 0.1f) && Near(slot.m_Offset[1], 0.2f) && Near(slot.m_Rotation, 0.5f)));

	CHECK((Near(slot.m_Scale[0], 2.0f) && Near(slot.m_Scale[1], 3.0f)));
	CHECK(model.m_Images[0].m_IsSrgb); // used as base colour

	REQUIRE(model.m_Samplers.size() == 2);
	const render::ModelSampler& mirrored = model.m_Samplers[0];
	CHECK((mirrored.m_WrapU == render::SamplerWrap::MIRRORED_REPEAT &&
		mirrored.m_WrapV == render::SamplerWrap::CLAMP_TO_EDGE));

	CHECK((mirrored.m_MagFilter == render::SamplerFilter::NEAREST &&
		mirrored.m_MinFilter == render::SamplerFilter::LINEAR));

	// LINEAR_MIPMAP_NEAREST
	CHECK((mirrored.m_MipFilter == render::SamplerFilter::NEAREST && mirrored.m_UsesMips));

	const render::ModelSampler& plain = model.m_Samplers[1];
	CHECK((plain.m_WrapU == render::SamplerWrap::REPEAT && plain.m_WrapV == render::SamplerWrap::MIRRORED_REPEAT));
	// NEAREST: level 0 only
	CHECK((plain.m_MinFilter == render::SamplerFilter::NEAREST && !plain.m_UsesMips));

	// TEXCOORD_1 arrives on the primitives that have it, empty on the one that does not.
	REQUIRE(model.m_Primitives.size() == 3);
	REQUIRE(model.m_Primitives[0].m_SecondUv.size() == 6);
	CHECK((Near(model.m_Primitives[0].m_SecondUv[0], 0.25f) &&
		Near(model.m_Primitives[0].m_SecondUv[5], 1.0f)));

	CHECK(model.m_Primitives[2].m_SecondUv.empty());
}

TEST_CASE("TextureTransformMatrixFollowsTheSpecification")
{
	render::ModelTextureSlot slot;
	f32 matrix[6];
	render::TextureTransformMatrix(slot, matrix); // identity
	CHECK((Near(matrix[0], 1.0f) && Near(matrix[1], 0.0f) && Near(matrix[2], 0.0f)));
	CHECK((Near(matrix[3], 0.0f) && Near(matrix[4], 1.0f) && Near(matrix[5], 0.0f)));
	// KHR_texture_transform: uv' = T * R * S * uv with R = [cos sin; -sin cos]. A quarter turn maps (1, 0) to (0, -1), then the
	// offset is added; the scale applies first.
	slot.m_Rotation = 1.57079633f;
	slot.m_Scale[0] = 2.0f;
	slot.m_Scale[1] = 3.0f;
	slot.m_Offset[0] = 0.5f;
	slot.m_Offset[1] = 0.25f;
	render::TextureTransformMatrix(slot, matrix);
	const f32 u = 1.0f;
	const f32 v = 0.0f;
	CHECK(Near(matrix[0] * u + matrix[1] * v + matrix[2], 0.5f, 1e-4f));
	// scaled to (2, 0), rotated to (0, -2)
	CHECK(Near(matrix[3] * u + matrix[4] * v + matrix[5], 0.25f - 2.0f, 1e-4f));
}

TEST_CASE("ImportReadsMaterialExtensions")
{
	render::ModelAsset model;
	render::GLTFReport report;
	REQUIRE(ImportText(MaterialsGLTF(), model, report));
	const render::ModelMaterial& glass = model.m_Materials[2];
	CHECK((Near(glass.m_EmissiveStrength, 3.0f) && Near(glass.m_Ior, 1.33f)));
	CHECK((Near(glass.m_SpecularFactor, 0.5f) && Near(glass.m_SpecularColor[1], 0.8f)));
	CHECK(glass.m_SpecularTexture.m_Image == 1);
	CHECK((Near(glass.m_ClearcoatFactor, 0.8f) && Near(glass.m_ClearcoatRoughness, 0.1f)));
	CHECK((glass.m_ClearcoatNormalTexture.m_Image == 1 && Near(glass.m_ClearcoatNormalScale, 0.7f)));

	// Defaults of a material without the extensions.
	const render::ModelMaterial& plain = model.m_Materials[0];
	CHECK((Near(plain.m_Ior, render::DEFAULT_IOR) && Near(plain.m_EmissiveStrength, 1.0f) && plain.m_ClearcoatFactor == 0.0f));

	CHECK((Near(plain.m_SpecularFactor, 1.0f) && Near(plain.m_SpecularColor[0], 1.0f)));
	// Transmission and volume are imported, so the importer has nothing to warn about for them.
	CHECK((Near(glass.m_TransmissionFactor, 0.5f) && glass.m_TransmissionTexture.m_Image == 1));
	// one image for transmission (red) and thickness (green): the slot holds both, nothing is packed
	CHECK(Near(glass.m_ThicknessFactor, 0.4f));
	CHECK((glass.m_IsTransmissionInTexture && glass.m_IsThicknessInTexture));
	CHECK((Near(glass.m_AttenuationDistance, 2.0f) && Near(glass.m_AttenuationColor[0], 0.9f)));
	CHECK((Near(glass.m_AttenuationColor[1], 0.5f) && Near(glass.m_AttenuationColor[2], 0.1f)));
	CHECK(!HasWarning(report, "KHR_materials_transmission"));
	CHECK(!HasWarning(report, "KHR_materials_volume"));
	// A material without the extensions: nothing passes light, nothing absorbs it.
	CHECK((plain.m_TransmissionFactor == 0.0f && plain.m_ThicknessFactor == 0.0f));
	CHECK((plain.m_AttenuationDistance == render::NO_ATTENUATION_DISTANCE &&
		plain.m_AttenuationColor[2] == 1.0f));
}

// KHR_materials_ior: an index of refraction of 0 is the mode for assets converted from specular-glossiness, "the Fresnel term
// MUST evaluate to 1.0", so the specular colour is the reflected colour.
TEST_CASE("AnIndexOfRefractionOfZeroReflectsTheWholeSpecularColour")
{
	const char* const text = R"({
	"asset": { "version": "2.0" },
	"extensionsUsed": [ "KHR_materials_ior", "KHR_materials_specular" ],
	"scene": 0,
	"scenes": [ { "nodes": [ 0 ] } ],
	"nodes": [ { "mesh": 0 } ],
	"meshes": [ { "primitives": [ { "attributes": { "POSITION": 0 }, "material": 0 } ] } ],
	"accessors": [ { "componentType": 5126, "count": 3, "type": "VEC3", "min": [ 0, 0, 0 ], "max": [ 0, 0, 0 ] } ],
	"materials": [ {
		"pbrMetallicRoughness": { "metallicFactor": 0 },
		"extensions": {
			"KHR_materials_ior": { "ior": 0 },
			"KHR_materials_specular": { "specularColorFactor": [ 0.9, 0.7, 0.3 ] }
		}
	} ]
})";

	render::ModelAsset model;
	render::GLTFReport report;
	REQUIRE(ImportText(text, model, report));
	REQUIRE(model.m_Materials.size() == 1);
	const render::PBRMaterialConstants constants = render::PackPBRMaterial(model.m_Materials[0]);
	CHECK(Near(constants.m_Dielectric[0], 1.0f));
	CHECK(Near(constants.m_SpecularColor[0], 0.9f));
}

TEST_CASE("PackedConstantsCarryTheMaterial")
{
	render::ModelAsset model;
	render::GLTFReport report;
	REQUIRE(ImportText(MaterialsGLTF(), model, report));
	const render::PBRMaterialConstants plain = render::PackPBRMaterial(model.m_Materials[0]);
	CHECK(Near(plain.m_Dielectric[0], 0.04f, 1e-6f)); // IOR 1.5
	CHECK((plain.m_EmissiveCutoff[3] == render::NO_ALPHA_TEST && plain.m_Dielectric[2] == 0.0f));
	const render::PBRMaterialConstants cutout = render::PackPBRMaterial(model.m_Materials[1]);
	CHECK((Near(cutout.m_EmissiveCutoff[3], 0.3f) && cutout.m_Dielectric[2] == 0.0f));
	// Slot 0 is the base colour: matrix rows, then translation and the UV set flag.
	CHECK((Near(cutout.m_UvMatrix[0][0], std::cos(0.5f) * 2.0f) &&
		Near(cutout.m_UvMatrix[0][1], std::sin(0.5f) * 3.0f)));

	CHECK
	(
		(Near(cutout.m_UvTranslation[0][0], 0.1f) &&
			Near(cutout.m_UvTranslation[0][1], 0.2f) &&
			(std::bit_cast<u32>(cutout.m_Clearcoat[3]) & 1u) != 0)
	);

	CHECK((std::bit_cast<u32>(plain.m_Clearcoat[3]) & 1u) == 0); // UV set 0
	const render::PBRMaterialConstants glass = render::PackPBRMaterial(model.m_Materials[2]);
	CHECK((Near(glass.m_Dielectric[0], render::DielectricF0FromIor(1.33f)) && Near(glass.m_Dielectric[1], 0.5f)));

	// blended, not tested
	CHECK((glass.m_Dielectric[2] == 1.0f && glass.m_EmissiveCutoff[3] == render::NO_ALPHA_TEST));

	// factor x strength 3
	CHECK((Near(glass.m_EmissiveCutoff[0], 1.5f) && Near(glass.m_EmissiveCutoff[1], 0.75f)));

	CHECK((Near(glass.m_SpecularColor[2], 0.7f) && Near(glass.m_Clearcoat[0], 0.8f) && Near(glass.m_Clearcoat[2], 0.7f)));

	// The feature bits: what the pixel shader may skip. A base colour texture asks for none of them.
	const auto featuresOf = [](const render::PBRMaterialConstants& constants)
	{
		return std::bit_cast<u32>(constants.m_Dielectric[3]);
	};

	CHECK(featuresOf(plain) == 0);
	CHECK(featuresOf(cutout) == render::PBR_FEATURE_DOUBLE_SIDED);
	CHECK
	(
		featuresOf(glass) ==
		(render::PBR_FEATURE_SPECULAR | render::PBR_FEATURE_CLEARCOAT | render::PBR_FEATURE_CLEARCOAT_NORMAL |
		 render::PBR_FEATURE_TRANSMISSION | render::PBR_FEATURE_TRANSMISSION_MAP | render::PBR_FEATURE_THICKNESS_MAP)
	);

	// Transmission and volume travel as factors: transmission, thickness, attenuation distance, IOR, then the attenuation
	// colour.
	CHECK((Near(glass.m_Transmission[0], 0.5f) && Near(glass.m_Transmission[1], 0.4f)));
	CHECK((Near(glass.m_Transmission[2], 2.0f) && Near(glass.m_Transmission[3], 1.33f)));
	CHECK((Near(glass.m_Attenuation[0], 0.9f) && Near(glass.m_Attenuation[2], 0.1f)));
	CHECK((featuresOf(plain) & render::PBR_FEATURE_TRANSMISSION) == 0);
	// Each bit on its own, on a material that has nothing else.
	render::ModelMaterial single = model.m_Materials[0];
	single.m_NormalTexture.m_Image = 0;
	CHECK(featuresOf(render::PackPBRMaterial(single)) == render::PBR_FEATURE_NORMAL_MAP);
	single = model.m_Materials[0];
	single.m_SpecularColorTexture.m_Image = 0;
	CHECK(featuresOf(render::PackPBRMaterial(single)) == render::PBR_FEATURE_SPECULAR);
	single = model.m_Materials[0];
	single.m_SpecularTexture.m_Image = 0;
	CHECK(featuresOf(render::PackPBRMaterial(single)) == render::PBR_FEATURE_SPECULAR);
	// A coat normal map without a coat asks for nothing; with a coat factor it asks for both.
	single = model.m_Materials[0];
	single.m_ClearcoatNormalTexture.m_Image = 0;
	CHECK(featuresOf(render::PackPBRMaterial(single)) == 0);
	single.m_ClearcoatFactor = 0.5f;
	CHECK
	(
		featuresOf(render::PackPBRMaterial(single)) == (render::PBR_FEATURE_CLEARCOAT |
			render::PBR_FEATURE_CLEARCOAT_NORMAL)
	);

	single.m_ClearcoatNormalTexture.m_Image = render::NO_MODEL_INDEX;
	CHECK(featuresOf(render::PackPBRMaterial(single)) == render::PBR_FEATURE_CLEARCOAT);
	// The register of each texture slot: core slots keep t0..t4, the environment owns t5..t7, extensions follow.
	CHECK
	(
		(render::PBRRegisterOfSlot(render::PBR_SLOT_EMISSIVE) == 4 &&
			render::PBRRegisterOfSlot(render::PBR_SLOT_SPECULAR) == 8)
	);

	CHECK
	(
		(render::PBRRegisterOfSlot(render::PBR_SLOT_CLEARCOAT_NORMAL) == 12 &&
			render::PBRRegisterOfSlot(render::PBR_SLOT_TRANSMISSION) == 13)
	);

	// The sheen slot takes t14, so the transmission shader reads it too and the scene atlas after it, at t15 (the last of SDL
	// GPU's 16).
	CHECK
	(
		(render::PBRRegisterOfSlot(render::PBR_SLOT_SHEEN) == 14 &&
			render::PBR_MODEL_SAMPLER_COUNT == 15 &&
			render::PBR_SCENE_COLOR_REGISTER == 15 &&
			render::PBR_TRANSMISSION_SAMPLER_COUNT == 16)
	);
}

TEST_CASE("PackedTextureTransformsCoverEverySlot")
{
	render::ModelMaterial material;

	for (u32 slot = 0; slot < render::PBR_TEXTURE_SLOT_COUNT; ++slot)
	{
		render::ModelTextureSlot& texture = const_cast<render::ModelTextureSlot&>(render::PBRSlotOf(material, slot));
		texture.m_Offset[0] = static_cast<f32>(slot) + 0.25f;
		texture.m_Offset[1] = -static_cast<f32>(slot) - 0.5f;
		texture.m_Scale[0] = static_cast<f32>(slot) + 1.0f;
		texture.m_Scale[1] = static_cast<f32>(slot) + 2.0f;
		texture.m_Rotation = 0.2f * static_cast<f32>(slot);
		texture.m_TexCoord = slot % 2;
	}

	const render::PBRMaterialConstants constants = render::PackPBRMaterial(material);
	const u32 uvSetBits = std::bit_cast<u32>(constants.m_Clearcoat[3]);

	for (u32 slot = 0; slot < render::PBR_TEXTURE_SLOT_COUNT; ++slot)
	{
		const render::ModelTextureSlot& texture = render::PBRSlotOf(material, slot);
		f32 matrix[6];
		render::TextureTransformMatrix(texture, matrix);
		const f32* rows = constants.m_UvMatrix[slot];
		const f32* translation = &constants.m_UvTranslation[slot / 2][(slot % 2) * 2];
		CHECK((Near(rows[0], matrix[0]) && Near(rows[1], matrix[1])));
		CHECK((Near(rows[2], matrix[3]) && Near(rows[3], matrix[4])));
		CHECK((Near(translation[0], matrix[2]) && Near(translation[1], matrix[5])));
		CHECK(((uvSetBits >> slot) & 1u) == texture.m_TexCoord);
	}
}

TEST_CASE("DielectricReflectanceFromIor")
{
	CHECK(Near(render::DielectricF0FromIor(1.5f), 0.04f, 1e-6f));
	CHECK(Near(render::DielectricF0FromIor(1.0f), 0.0f));
	CHECK(render::DielectricF0FromIor(2.4f) > 0.16f); // diamond-like
}

TEST_CASE("ParallelImageDecodingGivesTheSameModel")
{
	jobs::JobSystem jobSystem({ .m_WorkerThreadCount = 2 });
	render::ModelAsset serial;
	render::ModelAsset parallel;
	render::GLTFReport serialReport;
	render::GLTFReport parallelReport;
	REQUIRE(ImportText(MaterialsGLTF(), serial, serialReport));
	REQUIRE(ImportText(MaterialsGLTF(), parallel, parallelReport, { .m_Jobs = &jobSystem }));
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
	// Two black and two white opaque texels.
	render::ModelImage checker;
	checker.m_Width = 2;
	checker.m_Height = 2;
	checker.m_Rgba = { 0, 0, 0, 255, 255, 255, 255, 255, 255, 255, 255, 255, 0, 0, 0, 255 };
	checker.m_IsSrgb = true;
	const render::ImageMipChain srgb = render::BuildImageMipChain(checker, render::TextureRole::COLOR);
	REQUIRE(srgb.m_Levels.size() == 2);
	// Half of the light is 188 in sRGB.
	CHECK((srgb.m_Levels[1][0] == 188 && srgb.m_Levels[1][1] == 188 && srgb.m_Levels[1][2] == 188));
	CHECK(srgb.m_Levels[1][3] == 255);

	// Data is averaged as stored, and alpha is never colour: it stays the plain mean (half of the texels are transparent).
	checker.m_Rgba = { 0, 0, 0, 0, 255, 255, 255, 255, 255, 255, 255, 255, 0, 0, 0, 0 };
	checker.m_IsSrgb = false;
	const render::ImageMipChain stored = render::BuildImageMipChain(checker, render::TextureRole::DATA);
	REQUIRE(stored.m_Levels.size() == 2);
	CHECK((stored.m_Levels[1][0] == 128 && stored.m_Levels[1][3] == 128));
}

TEST_CASE("MipChainsHalveDownToOnePixelAndAreIdenticalWithJobs")
{
	render::ModelImage image;
	image.m_Width = 4;
	image.m_Height = 2;
	image.m_Rgba.resize(4 * 2 * 4);

	for (size_t i = 0; i < image.m_Rgba.size(); ++i)
	{
		image.m_Rgba[i] = static_cast<u8>(i * 8);
	}

	const render::ImageMipChain serial = render::BuildImageMipChain(image, render::TextureRole::DATA);
	REQUIRE(serial.m_Levels.size() == 3); // 4 x 2, 2 x 1, 1 x 1
	CHECK((serial.m_Widths[1] == 2 && serial.m_Heights[1] == 1 && serial.m_Widths[2] == 1));
	// Level 1 pixel 0 is the rounded mean of the four source pixels (0,0) (1,0) (0,1) (1,1) per channel.
	const std::vector<u8>& level0 = serial.m_Levels[0];
	const u32 expected = (level0[0] + level0[4] + level0[16] + level0[20] + 2) / 4;
	CHECK(serial.m_Levels[1][0] == expected);
	// Level 0 is the image itself, and level 2 is made from level 1 (2 x 1: two texels along x, the one row along y).
	CHECK(level0 == image.m_Rgba);
	const std::vector<u8>& level1 = serial.m_Levels[1];
	const u32 expectedLast = (2u * level1[0] + 2u * level1[4] + 2) / 4;
	CHECK(serial.m_Levels[2][0] == expectedLast);
	// an image that did not decode has an empty chain
	CHECK(render::BuildImageMipChain(render::ModelImage{}, render::TextureRole::DATA).m_Levels.empty());

	// Tall enough that level 1 is filtered by several jobs, with an odd width and height.
	render::ModelImage tall;
	tall.m_Width = 5;
	tall.m_Height = render::MIP_ROWS_PER_JOB * 8 + 3;
	tall.m_Rgba.resize(static_cast<size_t>(tall.m_Width) * tall.m_Height * 4);

	for (size_t i = 0; i < tall.m_Rgba.size(); ++i)
	{
		tall.m_Rgba[i] = static_cast<u8>(i * 7 + i / 31);
	}

	jobs::JobSystem jobSystem({ .m_WorkerThreadCount = 2 });
	const render::ImageMipChain tallSerial = render::BuildImageMipChain(tall, render::TextureRole::DATA);
	const render::ImageMipChain tallParallel = render::BuildImageMipChain(tall, render::TextureRole::DATA, &jobSystem);
	CHECK(tallSerial.m_Levels == tallParallel.m_Levels);
	render::ImageMipChain withoutBase =
		render::BuildImageMipChain(tall, render::TextureRole::DATA, nullptr, render::MipChainBase::LEFT_IN_IMAGE);

	CHECK(withoutBase.m_Levels[0].empty());
	withoutBase.m_Levels[0] = tallSerial.m_Levels[0];
	CHECK(withoutBase.m_Levels == tallSerial.m_Levels);
	CHECK(tallSerial.m_Widths == tallParallel.m_Widths);
	CHECK(tallSerial.m_Heights == tallParallel.m_Heights);
	// The last pixel of level 1 (a row of the last job). Both sides are odd, so it reads the last three columns and rows;
	// the weights along a side of 2n + 1 texels, for the last of the n texels, are 1, n and n.
	REQUIRE(tallParallel.m_Levels.size() > 1);
	const u32 halfWidth = tall.m_Width / 2;
	const u32 halfHeight = tall.m_Height / 2;
	const u32 columnWeights[3] = { 1, halfWidth, halfWidth };
	const u32 rowWeights[3] = { 1, halfHeight, halfHeight };
	u64 weightedSum = 0;

	for (u32 dy = 0; dy < 3; ++dy)
	{
		for (u32 dx = 0; dx < 3; ++dx)
		{
			const u32 sourceX = tall.m_Width - 3 + dx;
			const u32 sourceY = tall.m_Height - 3 + dy;
			const size_t source = (static_cast<size_t>(sourceY) * tall.m_Width + sourceX) * 4;
			weightedSum += static_cast<u64>(tall.m_Rgba[source]) * columnWeights[dx] * rowWeights[dy];
		}
	}

	const u64 totalWeight = static_cast<u64>(tall.m_Width) * tall.m_Height;
	const size_t lastPixel = (static_cast<size_t>(halfHeight - 1) * halfWidth + halfWidth - 1) * 4;
	CHECK(tallParallel.m_Levels[1][lastPixel] == (weightedSum + totalWeight / 2) / totalWeight);
}

TEST_CASE("MipChainsOfOddSizesKeepTheLastRowAndColumn")
{
	// 5 x 3, black but for the far corner: halved to 2 x 1, whose second texel covers that corner.
	render::ModelImage image;
	image.m_Width = 5;
	image.m_Height = 3;
	image.m_Rgba.assign(5 * 3 * 4, 0);
	image.m_Rgba[(2 * 5 + 4) * 4] = 255;
	const render::ImageMipChain chain = render::BuildImageMipChain(image, render::TextureRole::DATA);
	REQUIRE(chain.m_Levels.size() == 3);
	REQUIRE((chain.m_Widths[1] == 2 && chain.m_Heights[1] == 1));
	// Weight 2 of 5 along x and 1 of 3 along y: 255 * 2 / 15 = 34.
	CHECK(chain.m_Levels[1][0] == 0);
	CHECK(chain.m_Levels[1][4] == 34);
	// Every texel counts the same: the last level is the mean of the whole image, 255 / 15 = 17.
	CHECK(chain.m_Levels[2][0] == 17);
}

TEST_CASE("PackedVertexKeepsDirectionsAndBitangentSigns")
{
	constexpr u32 SPHERE_DIRECTIONS = 10000;
	// radians; spreads the points of the spiral evenly over the sphere
	constexpr f32 GOLDEN_ANGLE = 2.39996323f;
	constexpr f64 LARGEST_ALLOWED_ERROR_DEGREES = 0.01;
	std::vector<core::Vec3> directions;

	for (u32 i = 0; i < SPHERE_DIRECTIONS; ++i)
	{
		const f32 z = 1.0f - 2.0f * (static_cast<f32>(i) + 0.5f) / static_cast<f32>(SPHERE_DIRECTIONS);

		const f32 radius = std::sqrt(1.0f - z * z);
		const f32 angle = static_cast<f32>(i) * GOLDEN_ANGLE;
		directions.push_back
		(
			{
				.x = radius * std::cos(angle),
				.y = radius * std::sin(angle),
				.z = z,
			}
		);
	}

	// The axes, and directions next to -Z in all four quadrants: they land on the corners of the octahedral square, one of
	// which is the code for "no tangent".
	for (const f32 sign : { 1.0f, -1.0f })
	{
		directions.push_back
		(
			{
				.x = sign,
				.y = 0.0f,
				.z = 0.0f,
			}
		);

		directions.push_back
		(
			{
				.x = 0.0f,
				.y = sign,
				.z = 0.0f,
			}
		);

		directions.push_back
		(
			{
				.x = 0.0f,
				.y = 0.0f,
				.z = sign,
			}
		);

		directions.push_back
		(
			{
				.x = sign * 1e-7f,
				.y = 1e-7f,
				.z = -1.0f,
			}
		);

		directions.push_back
		(
			{
				.x = sign * 1e-7f,
				.y = -1e-7f,
				.z = -1.0f,
			}
		);
	}

	f64 largestError = 0.0;
	u32 wrongSigns = 0;
	u32 lostTangents = 0;

	for (const core::Vec3 direction : directions)
	{
		for (const f32 bitangentSign : { 1.0f, -1.0f })
		{
			render::Vertex vertex;
			vertex.m_Normal[0] = direction.x;
			vertex.m_Normal[1] = direction.y;
			vertex.m_Normal[2] = direction.z;
			const f32 tangent[render::MODEL_TANGENT_FLOATS] =
			{
				direction.x,
				direction.y,
				direction.z,
				bitangentSign,
			};

			const render::PackedVertex packed = render::PackVertex(vertex, nullptr, tangent);
			largestError = std::max(largestError, AngleInDegrees(direction, render::DecodeOctahedral(packed.m_Normal)));

			largestError = std::max(largestError, AngleInDegrees(direction, render::DecodeOctahedral(packed.m_Tangent)));

			wrongSigns += ((packed.m_Tangent[1] & 1) != 0) == (bitangentSign < 0.0f) ? 0u : 1u;
			lostTangents +=
				packed.m_Tangent[0] == render::PACKED_NO_TANGENT && packed.m_Tangent[1] == render::PACKED_NO_TANGENT
					? 1u
					: 0u;
		}
	}

	CHECK(largestError < LARGEST_ALLOWED_ERROR_DEGREES);
	CHECK(wrongSigns == 0);
	CHECK(lostTangents == 0);
}

TEST_CASE("PackedVertexMapsANotANumberCoordinateToZero")
{
	constexpr f32 NOT_A_NUMBER = std::numeric_limits<f32>::quiet_NaN();
	render::Vertex vertex;
	vertex.m_Uv[0] = NOT_A_NUMBER;
	vertex.m_Uv[1] = 0.5f;
	const f32 tangent[render::MODEL_TANGENT_FLOATS] = { 1.0f, 0.0f, 0.0f, 1.0f };
	const render::PackedVertex packed = render::PackVertex(vertex, nullptr, tangent);

	CHECK(packed.m_Uv0[0] == core::FloatToHalf(0.0f));
	CHECK(packed.m_Uv0[1] == core::FloatToHalf(0.5f));
}

// Full-precision texture coordinates: the half-float UV error in texels, by hand.
// 0.7 sits on the grid of 2^-11 (1433.6 steps: off by 0.4 of a step, 0.000195 UV, 0.2 texel of 1024).
// 16.3 sits on 2^-6 (1043.2 steps: 0.003125 UV, 3.2 texels): the error doubles with the largest coordinate.
TEST_CASE("HalfUvErrorInTexelsFollowsTheLargestCoordinate")
{
	render::ModelAsset model;
	model.m_Primitives.resize(1);
	model.m_Primitives[0].m_Mesh.m_Vertices.resize(2);
	model.m_Primitives[0].m_Mesh.m_Vertices[0].m_Uv[0] = 0.7f;
	model.m_Primitives[0].m_Mesh.m_Vertices[1].m_Uv[1] = 0.25f; // exact as a half float

	CHECK(render::WorstHalfUVErrorInTexels(model) == 0.0f); // no image: no texel to measure

	model.m_Images.resize(2);
	model.m_Images[0].m_Width = 256;
	model.m_Images[0].m_Height = 1024;
	model.m_Images[1].m_Width = 512;
	model.m_Images[1].m_Height = 512;
	CHECK(render::WorstHalfUVErrorInTexels(model) == doctest::Approx(0.2f).epsilon(0.02));
	CHECK(render::WorstHalfUVErrorInTexels(model) < render::HALF_UV_WARNING_TEXELS);

	// a texture transform that tiles the image 16 times enlarges the error as well
	model.m_Materials.resize(1);
	model.m_Materials[0].m_BaseColorTexture.m_Image = 0;
	model.m_Materials[0].m_BaseColorTexture.m_Scale[0] = 16.0f;
	model.m_Primitives[0].m_Material = 0;
	CHECK(render::WorstHalfUVErrorInTexels(model) == doctest::Approx(3.2f).epsilon(0.02));
	model.m_Primitives[0].m_Material = render::NO_MODEL_INDEX;

	model.m_Primitives[0].m_SecondUv = { 16.3f, 0.0f, 0.0f, 0.0f };
	CHECK(render::WorstHalfUVErrorInTexels(model) == doctest::Approx(3.2f).epsilon(0.02));
	CHECK(render::WorstHalfUVErrorInTexels(model) > render::HALF_UV_WARNING_TEXELS);

	// a coordinate that is exact as a half float, however large, has no error
	model.m_Primitives[0].m_Mesh.m_Vertices[0].m_Uv[0] = 0.0f;
	model.m_Primitives[0].m_SecondUv = { 64.0f, -8.5f, 0.0f, 0.0f };
	CHECK(render::WorstHalfUVErrorInTexels(model) == 0.0f);

	// a second set of the wrong size is not packed, so it cannot cause an error
	model.m_Primitives[0].m_SecondUv = { 16.3f };
	CHECK(render::WorstHalfUVErrorInTexels(model) == 0.0f);

	// a coordinate past the largest half float is clamped by the packer: the excess is the error (65600 - 65504 = 96 texels)
	model.m_Images.resize(1);
	model.m_Images[0].m_Width = 1;
	model.m_Images[0].m_Height = 1;
	model.m_Primitives[0].m_Mesh.m_Vertices[0].m_Uv[0] = 65600.0f;
	CHECK(render::WorstHalfUVErrorInTexels(model) == doctest::Approx(96.0f));
}

// The measured error against the real packer: the largest |uv - half(uv)|, with half(uv) decoded from the bits
// FloatToHalf makes, equals WorstHalfUVErrorInTexels at an image edge of 1.
TEST_CASE("HalfUvErrorMatchesTheHalfFloatTheVertexStores")
{
	const auto decodeHalf = [](u16 bits)
	{
		const f32 sign = (bits & 0x8000u) != 0 ? -1.0f : 1.0f;
		const i32 exponent = static_cast<i32>((bits >> 10) & 0x1Fu);
		const f32 fraction = static_cast<f32>(bits & 0x3FFu);

		return exponent == 0 ? sign * std::ldexp(fraction, -24) : sign * std::ldexp(1024.0f + fraction, exponent - 25);
	};

	render::ModelAsset model;
	model.m_Images.resize(1);
	model.m_Images[0].m_Width = 1;
	model.m_Images[0].m_Height = 1;
	model.m_Primitives.resize(1);
	std::vector<render::Vertex>& vertices = model.m_Primitives[0].m_Mesh.m_Vertices;
	vertices.resize(4096);
	std::mt19937 random(20261220);
	std::uniform_real_distribution<f32> uniform(-70.0f, 70.0f);
	f32 expected = 0.0f;

	for (render::Vertex& vertex : vertices)
	{
		vertex.m_Uv[0] = uniform(random);
		vertex.m_Uv[1] = uniform(random) * 0.001f;
		expected = std::max
		(
			{
				expected,
				std::fabs(vertex.m_Uv[0] - decodeHalf(core::FloatToHalf(vertex.m_Uv[0]))),
				std::fabs(vertex.m_Uv[1] - decodeHalf(core::FloatToHalf(vertex.m_Uv[1]))),
			}
		);
	}

	CHECK(expected > 0.0f);
	CHECK(render::WorstHalfUVErrorInTexels(model) == doctest::Approx(expected).epsilon(1e-6));
}

TEST_CASE("PackedModelVerticesHoldEveryPrimitiveAndMarkWhatItLacks")
{
	// Three primitives: no optional attribute (3 vertices); UV set 1 and a tangent array of the wrong size, which counts as
	// none (2 vertices); both (4 vertices). Every position and texture coordinate is distinct and exact as a half float.
	constexpr u32 PRIMITIVE_COUNT = 3;
	const u32 vertexCounts[PRIMITIVE_COUNT] = { 3, 2, 4 };
	render::ModelAsset model;
	f32 value = 1.0f;

	for (const u32 vertexCount : vertexCounts)
	{
		render::ModelPrimitive primitive;
		primitive.m_Mesh.m_Vertices.resize(vertexCount);

		for (render::Vertex& vertex : primitive.m_Mesh.m_Vertices)
		{
			vertex.m_Position[0] = value++;
			vertex.m_Position[1] = value++;
			vertex.m_Position[2] = value++;
			vertex.m_Normal[1] = 1.0f;
			vertex.m_Uv[0] = value++;
			vertex.m_Uv[1] = -value++;
		}

		model.m_Primitives.push_back(primitive);
	}

	for (u32 p = 1; p < PRIMITIVE_COUNT; ++p)
	{
		for (u32 i = 0; i < vertexCounts[p] * render::MODEL_SECOND_UV_FLOATS; ++i)
		{
			model.m_Primitives[p].m_SecondUv.push_back(value++);
		}
	}

	model.m_Primitives[1].m_Tangents.assign(render::MODEL_TANGENT_FLOATS, 1.0f);

	for (u32 v = 0; v < vertexCounts[2]; ++v)
	{
		const f32 tangent[render::MODEL_TANGENT_FLOATS] = { 1.0f, 0.0f, 0.0f, -1.0f };
		model.m_Primitives[2]
			.m_Tangents.insert(model.m_Primitives[2].m_Tangents.end(), tangent, tangent + render::MODEL_TANGENT_FLOATS);
	}

	// A tangent without a length is none.
	model.m_Primitives[2].m_Tangents[0] = 0.0f;

	const render::PackedModelVertices packed = render::PackModelVertices(model);
	CHECK((packed.m_BaseVertices == std::vector<u32>{ 0, 3, 5 }));
	REQUIRE(packed.m_Vertices.size() == 9);

	for (u32 p = 0; p < PRIMITIVE_COUNT; ++p)
	{
		const render::ModelPrimitive& primitive = model.m_Primitives[p];

		for (u32 v = 0; v < vertexCounts[p]; ++v)
		{
			const render::Vertex& source = primitive.m_Mesh.m_Vertices[v];
			const render::PackedVertex& vertex = packed.m_Vertices[packed.m_BaseVertices[p] + v];
			CHECK(std::memcmp(vertex.m_Position, source.m_Position, sizeof vertex.m_Position) == 0);
			CHECK(AngleInDegrees(render::DecodeOctahedral(vertex.m_Normal), { 0.0f, 1.0f, 0.0f }) < 0.01);
			CHECK((vertex.m_Uv0[0] == core::FloatToHalf(source.m_Uv[0]) &&
				vertex.m_Uv0[1] == core::FloatToHalf(source.m_Uv[1]))
			);

			const bool hasSecondUv = !primitive.m_SecondUv.empty();

			for (u32 axis = 0; axis < render::MODEL_SECOND_UV_FLOATS; ++axis)
			{
				const u16 expected =
					hasSecondUv
						? core::FloatToHalf(primitive.m_SecondUv[v * render::MODEL_SECOND_UV_FLOATS + axis])
						: u16{ 0 };

				CHECK(vertex.m_Uv1[axis] == expected);
			}

			const bool hasTangent = p == 2 && v > 0;
			const bool isMarkedAsNone =
				vertex.m_Tangent[0] == render::PACKED_NO_TANGENT &&
				vertex.m_Tangent[1] == render::PACKED_NO_TANGENT;
			CHECK(isMarkedAsNone != hasTangent);

			if (hasTangent)
			{
				CHECK(AngleInDegrees(render::DecodeOctahedral(vertex.m_Tangent), { 1.0f, 0.0f, 0.0f }) < 0.01);

				CHECK((vertex.m_Tangent[1] & 1) != 0);
			}
		}
	}
}

TEST_CASE("BlendedDrawsSortBackToFront")
{
	// Centres at z = 5, 1, 3, -3 seen from the origin: farthest first, the two equal ones keep their order.
	const std::vector<core::Vec3> centers =
	{
		{
			.x = 0,
			.y = 0,
			.z = 5,
		},
		{
			.x = 0,
			.y = 0,
			.z = 1,
		},
		{
			.x = 0,
			.y = 0,
			.z = 3,
		},
		{
			.x = 0,
			.y = 0,
			.z = -3,
		},
	};

	std::vector<u32> order = { 1, 3, 2, 0 };
	std::vector<u64> sortScratch;
	render::SortBackToFront
	(
		order,
		centers,
		{
			.x = 0,
			.y = 0,
			.z = 0,
		},
		sortScratch
	);

	CHECK((order == std::vector<u32>{ 0, 3, 2, 1 }));
	// From the other side the order flips.
	order = { 0, 1, 2, 3 };
	render::SortBackToFront
	(
		order,
		centers,
		{
			.x = 0,
			.y = 0,
			.z = 10,
		},
		sortScratch
	);

	CHECK((order == std::vector<u32>{ 3, 1, 2, 0 }));
}

TEST_CASE("SceneBuildersMakeBlendedMaskedAndTransformedMaterials")
{
	const render::ModelAsset alpha = render::MakeAlphaBlendModel();
	u32 blended = 0;
	u32 masked = 0;

	for (const render::ModelInstance& instance : alpha.m_Instances)
	{
		const render::AlphaMode mode = alpha.m_Materials[instance.m_Material].m_AlphaMode;
		blended += mode == render::AlphaMode::BLEND ? 1u : 0u;
		masked += mode == render::AlphaMode::MASK ? 1u : 0u;
	}

	CHECK((blended == 3 && masked == 1));
	const render::ModelAsset coat = render::MakeClearcoatTransformModel();
	u32 coated = 0;
	u32 usingSecondSet = 0;

	for (const render::ModelMaterial& material : coat.m_Materials)
	{
		coated += material.m_ClearcoatFactor > 0.0f ? 1u : 0u;
		usingSecondSet += material.m_BaseColorTexture.m_TexCoord == 1 ? 1u : 0u;
	}

	CHECK((coated == 4 && usingSecondSet == 1));
}

// The material structs are reflected (metagen): the inspector reads their fields and they serialise to JSON.
TEST_CASE("MaterialStructsAreReflectedAndSerialise")
{
	reflect::Registry registry = reflect::MakeRegistry();
	REFLECT_MODULE_FUNCTION(prismlab_render_core)(registry);
	std::string errors;
	const bool isFinalized = reflect::FinalizeRegistry(registry, &errors);
	CHECK_MESSAGE(isFinalized, errors.c_str());
	REQUIRE(isFinalized);
	const reflect::TypeInfo* materialType = reflect::TypeOf<render::ModelMaterial>(registry);
	const reflect::TypeInfo* slotType = reflect::TypeOf<render::ModelTextureSlot>(registry);
	const reflect::TypeInfo* samplerType = reflect::TypeOf<render::ModelSampler>(registry);
	REQUIRE((materialType != nullptr && slotType != nullptr && samplerType != nullptr));
	CHECK(reflect::FindField(*materialType, "m_ClearcoatFactor") != nullptr);
	CHECK(reflect::FindField(*slotType, "m_Rotation") != nullptr);

	render::ModelMaterial material;
	material.m_Name = "coated";
	material.m_AlphaMode = render::AlphaMode::BLEND;
	material.m_ClearcoatFactor = 0.6f;
	material.m_Ior = 1.7f;
	material.m_BaseColorTexture.m_Image = 3;
	material.m_BaseColorTexture.m_Rotation = 0.25f;
	material.m_BaseColorTexture.m_Scale[1] = 4.0f;
	std::string text;
	reflect::WriteJSON(text, &material, *materialType);
	render::ModelMaterial back;
	REQUIRE(reflect::ReadJSON(text, &back, *materialType).m_IsOk);
	CHECK((back.m_Name == "coated" && back.m_AlphaMode == render::AlphaMode::BLEND));
	CHECK((back.m_ClearcoatFactor == 0.6f && back.m_Ior == 1.7f));
	CHECK
	(
		(back.m_BaseColorTexture.m_Image == 3 &&
			back.m_BaseColorTexture.m_Rotation == 0.25f &&
			back.m_BaseColorTexture.m_Scale[1] == 4.0f)
	);

	render::ModelSampler sampler;
	sampler.m_WrapU = render::SamplerWrap::CLAMP_TO_EDGE;
	sampler.m_UsesMips = false;
	reflect::WriteJSON(text, &sampler, *samplerType);
	render::ModelSampler samplerBack;
	REQUIRE(reflect::ReadJSON(text, &samplerBack, *samplerType).m_IsOk);
	CHECK((samplerBack.m_WrapU == render::SamplerWrap::CLAMP_TO_EDGE && !samplerBack.m_UsesMips));
}

TEST_CASE("PackedModelVerticesUseThePassedAllocator")
{
	render::ModelAsset model;
	model.m_Primitives.resize(2);
	model.m_Primitives[0].m_Mesh.m_Vertices.resize(2);
	model.m_Primitives[1].m_Mesh.m_Vertices.resize(1);
	model.m_Primitives[1].m_Mesh.m_Vertices[0].m_Position[0] = 7.0f;
	core::AllocationTracker tracker
	{
		.m_Parent = core::HeapAllocator(),
		.m_Name = "packed vertices",
	};

	{
		core::Array<render::PackedVertex> vertices(core::TrackingAllocator(tracker));
		core::Array<u32> baseVertices(core::TrackingAllocator(tracker));
		REQUIRE(render::PackModelVertices(model, vertices, baseVertices));
		CHECK(core::GetAllocationStats(tracker).m_AllocationCount == 2);
		REQUIRE(vertices.m_Count == 3);
		REQUIRE(baseVertices.m_Count == 2);
		CHECK(baseVertices[0] == 0);
		CHECK(baseVertices[1] == 2);
		CHECK(vertices[2].m_Position[0] == 7.0f);
	}
	CHECK(core::ReportLeaks(tracker, false) == 0);
	alignas(16) u8 memory[4] = {};
	core::Arena arena = core::CreateArenaFromBuffer(memory, sizeof memory);
	core::Array<render::PackedVertex> vertices(core::ArenaAllocator(arena));
	core::Array<u32> baseVertices(core::ArenaAllocator(arena));
	CHECK(!render::PackModelVertices(model, vertices, baseVertices));
}

namespace
{
	// KHR_materials_sheen in four forms: factors only (ToyCar's fabric), one image for colour and roughness, two different
	// images (packed into one), the roughness image alone.
	std::string SheenGLTF()
	{
		std::string text = R"({
  "asset": { "version": "2.0" },
  "extensionsUsed": [ "KHR_materials_sheen" ],
  "extensionsRequired": [ "KHR_materials_sheen" ],
  "scene": 0,
  "scenes": [ { "nodes": [ 0 ] } ],
  "nodes": [ { "mesh": 0 } ],
  "meshes": [ { "primitives": [
    { "attributes": { "POSITION": 0, "TEXCOORD_0": 1 }, "indices": 3, "material": 0 },
    { "attributes": { "POSITION": 0, "TEXCOORD_0": 1 }, "indices": 3, "material": 1 },
    { "attributes": { "POSITION": 0, "TEXCOORD_0": 1 }, "indices": 3, "material": 2 },
    { "attributes": { "POSITION": 0, "TEXCOORD_0": 1 }, "indices": 3, "material": 3 } ] } ],
  "images": [ { "uri": ")";
		text += PNG_2X2_DATA_URI;
		text += R"(" }, { "uri": ")";
		text += PNG_2X2_DATA_URI;
		text += R"(" } ],
  "textures": [ { "source": 0 }, { "source": 1 } ],
  "materials": [
    { "name": "fabric", "extensions": { "KHR_materials_sheen": { "sheenColorFactor": [ 1, 0, 0 ], "sheenRoughnessFactor":
	    0.5 } } },
    { "name": "velvet", "extensions": { "KHR_materials_sheen": { "sheenColorFactor": [ 0.5, 0.6, 0.7 ],
	    "sheenRoughnessFactor": 0.8,
      "sheenColorTexture": { "index": 0 }, "sheenRoughnessTexture": { "index": 0 } } } },
    { "name": "split", "extensions": { "KHR_materials_sheen": { "sheenColorFactor": [ 1, 1, 1 ], "sheenRoughnessFactor": 0.3,
      "sheenColorTexture": { "index": 0 }, "sheenRoughnessTexture": { "index": 1 } } } },
    { "name": "roughOnly", "extensions": { "KHR_materials_sheen": { "sheenColorFactor": [ 0.2, 0.2, 0.2 ],
	    "sheenRoughnessFactor": 1.5,
      "sheenRoughnessTexture": { "index": 1 } } } } ],
  "buffers": [ { "byteLength": 92, "uri": ")";
		text += BufferURI();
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

	u32 FeaturesOf(const render::ModelMaterial& material)
	{
		return std::bit_cast<u32>(render::PackPBRMaterial(material).m_Dielectric[3]);
	}
} // namespace

TEST_CASE("ImportReadsSheen")
{
	render::ModelAsset model;
	render::GLTFReport report;
	// extensionsRequired lists the sheen: an importer that did not implement it would refuse the file.
	REQUIRE(ImportText(SheenGLTF(), model, report));
	REQUIRE(model.m_Materials.size() == 4);
	CHECK(!HasWarning(report, "which is not imported"));

	const render::ModelMaterial& fabric = model.m_Materials[0];
	CHECK((Near(fabric.m_SheenColor[0], 1.0f) && fabric.m_SheenColor[1] == 0.0f && Near(fabric.m_SheenRoughness, 0.5f)));

	CHECK
	(
		(fabric.m_SheenTexture.m_Image == render::NO_MODEL_INDEX &&
			!fabric.m_IsSheenColorInTexture &&
			!fabric.m_IsSheenRoughnessInTexture)
	);

	const render::ModelMaterial& velvet = model.m_Materials[1];
	CHECK((velvet.m_SheenTexture.m_Image == 0 && velvet.m_IsSheenColorInTexture && velvet.m_IsSheenRoughnessInTexture));

	// the colour is sRGB, the alpha is not converted
	CHECK(model.m_Images[velvet.m_SheenTexture.m_Image].m_IsSrgb);

	// two images: a packed one after the file's two, holding both
	const render::ModelMaterial& split = model.m_Materials[2];
	CHECK((split.m_SheenTexture.m_Image == 2 && split.m_IsSheenColorInTexture && split.m_IsSheenRoughnessInTexture));

	CHECK(model.m_Images.size() == 3);
	CHECK(!HasWarning(report, "different UV sets"));

	const render::ModelMaterial& roughOnly = model.m_Materials[3];
	CHECK((roughOnly.m_SheenTexture.m_Image == 1 && !roughOnly.m_IsSheenColorInTexture && roughOnly.m_IsSheenRoughnessInTexture)
	);

	CHECK(Near(roughOnly.m_SheenRoughness, 1.0f)); // clamped to [0, 1]
}

TEST_CASE("PackedConstantsCarryTheSheen")
{
	render::ModelAsset model;
	render::GLTFReport report;
	REQUIRE(ImportText(SheenGLTF(), model, report));
	const render::PBRMaterialConstants fabric = render::PackPBRMaterial(model.m_Materials[0]);
	CHECK((Near(fabric.m_Sheen[0], 1.0f) && fabric.m_Sheen[1] == 0.0f && Near(fabric.m_Sheen[3], 0.5f)));

	CHECK(FeaturesOf(model.m_Materials[0]) == render::PBR_FEATURE_SHEEN);
	CHECK
	(
		FeaturesOf(model.m_Materials[1]) ==
		(render::PBR_FEATURE_SHEEN | render::PBR_FEATURE_SHEEN_COLOR_MAP | render::PBR_FEATURE_SHEEN_ROUGHNESS_MAP)
	);

	CHECK
	(
		FeaturesOf(model.m_Materials[2]) ==
		(render::PBR_FEATURE_SHEEN | render::PBR_FEATURE_SHEEN_COLOR_MAP | render::PBR_FEATURE_SHEEN_ROUGHNESS_MAP)
	);

	CHECK(FeaturesOf(model.m_Materials[3]) == (render::PBR_FEATURE_SHEEN | render::PBR_FEATURE_SHEEN_ROUGHNESS_MAP));

	// Black sheen is no sheen layer: no bit, so the shader runs the code of a material without the extension.
	render::ModelMaterial black = model.m_Materials[1];
	black.m_SheenColor[0] = black.m_SheenColor[1] = black.m_SheenColor[2] = 0.0f;
	CHECK(FeaturesOf(black) == 0);
	CHECK(FeaturesOf(render::ModelMaterial{}) == 0);
}

namespace
{
	// 2 x 2 RGBA (10, 20, 30, 40), (50, 60, 70, 80) / (90, 100, 110, 120), (130, 140, 150, 160)
	const char* const PNG_2X2_RAMP_DATA_URI =
		"data:image/png;base64,iVBORw0KGgoAAAANSUhEUgAAAAIAAAACCAYAAABytg0kAAAAGklEQVR42mPgEpHTMLJxC2CISsmra"
		"OqZtgAAIVoFUU6E2PwAAAAASUVORK5CYII=";
	// 1 x 1 RGBA (1, 2, 3, 200)
	const char* const PNG_1X1_DATA_URI =
		"data:image/png;base64,iVBORw0KGgoAAAANSUhEUgAAAAEAAAABCAYAAAAfFcSJAAAADUlEQVR42mNgZGI+AQAA3QDPIpHLU"
		"QAAAABJRU5ErkJggg==";
	constexpr u32 RAMP_TEXELS = 4;
	constexpr u8 ONE_TEXEL_GREEN = 2;
	constexpr u8 ONE_TEXEL_ALPHA = 200;

	// Separate textures that the shader reads through one slot: sheen colour (the 2 x 2 ramp) with sheen roughness (a 1 x 1
	// image), transmission (the ramp) with thickness (the 1 x 1), and a pair whose roughness texture has its own transform.
	std::string SeparateTexturesGLTF()
	{
		std::string text = R"({
  "asset": { "version": "2.0" },
  "extensionsUsed": [ "KHR_materials_sheen", "KHR_materials_transmission", "KHR_materials_volume", "KHR_texture_transform" ],
  "scene": 0,
  "scenes": [ { "nodes": [ 0 ] } ],
  "nodes": [ { "mesh": 0 } ],
  "meshes": [ { "primitives": [
    { "attributes": { "POSITION": 0, "TEXCOORD_0": 1 }, "indices": 3, "material": 0 },
    { "attributes": { "POSITION": 0, "TEXCOORD_0": 1 }, "indices": 3, "material": 1 },
    { "attributes": { "POSITION": 0, "TEXCOORD_0": 1 }, "indices": 3, "material": 2 } ] } ],
  "images": [ { "uri": ")";
		text += PNG_2X2_RAMP_DATA_URI;
		text += R"(" }, { "uri": ")";
		text += PNG_1X1_DATA_URI;
		text += R"(" } ],
  "textures": [ { "source": 0 }, { "source": 1 } ],
  "materials": [
    { "name": "cloth", "extensions": { "KHR_materials_sheen": { "sheenColorFactor": [ 1, 1, 1 ], "sheenRoughnessFactor": 1,
      "sheenColorTexture": { "index": 0 }, "sheenRoughnessTexture": { "index": 1 } } } },
    { "name": "glass", "extensions": { "KHR_materials_transmission": { "transmissionFactor": 1, "transmissionTexture": {
	    "index": 0 } },
      "KHR_materials_volume": { "thicknessFactor": 0.5, "thicknessTexture": { "index": 1 } },
      "KHR_materials_sheen": { "sheenColorFactor": [ 1, 1, 1 ], "sheenColorTexture": { "index": 0 } } } },
    { "name": "shifted", "extensions": { "KHR_materials_sheen": { "sheenColorFactor": [ 1, 1, 1 ],
      "sheenColorTexture": { "index": 0 },
      "sheenRoughnessTexture": { "index": 1, "extensions": { "KHR_texture_transform": { "scale": [ 2, 2 ] } } } } } } ],
  "buffers": [ { "byteLength": 92, "uri": ")";
		text += BufferURI();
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
} // namespace

TEST_CASE("ImportPacksSeparateSheenColorAndRoughnessTextures")
{
	render::ModelAsset model;
	render::GLTFReport report;
	REQUIRE(ImportText(SeparateTexturesGLTF(), model, report));
	REQUIRE(model.m_Materials.size() == 3);
	const render::ModelMaterial& cloth = model.m_Materials[0];
	CHECK((cloth.m_IsSheenColorInTexture && cloth.m_IsSheenRoughnessInTexture));
	REQUIRE(cloth.m_SheenTexture.m_Image >= 2); // a packed image after the file's two
	const render::ModelImage& packed = model.m_Images[cloth.m_SheenTexture.m_Image];
	// the colour is sRGB, the roughness in the alpha is not converted
	CHECK(packed.m_IsSrgb);
	REQUIRE((packed.m_Width == 2 && packed.m_Height == 2 && packed.m_Rgba.size() == RAMP_TEXELS * 4));

	const render::ModelImage& ramp = model.m_Images[0];

	// rgb from the colour image, texel by texel; alpha from the roughness image (one texel, stretched over the larger one)
	for (u32 texel = 0; texel < RAMP_TEXELS; ++texel)
	{
		CAPTURE(texel);
		CHECK(std::memcmp(&packed.m_Rgba[texel * 4], &ramp.m_Rgba[texel * 4], 3) == 0);
		CHECK(packed.m_Rgba[texel * 4 + 3] == ONE_TEXEL_ALPHA);
	}

	CHECK
	(
		FeaturesOf(cloth) ==
		(render::PBR_FEATURE_SHEEN | render::PBR_FEATURE_SHEEN_COLOR_MAP | render::PBR_FEATURE_SHEEN_ROUGHNESS_MAP)
	);

	// Same UV set and transform: nothing to warn about. A roughness texture with its own transform is read with the colour's.
	const render::ModelMaterial& shifted = model.m_Materials[2];
	CHECK((shifted.m_IsSheenColorInTexture && shifted.m_IsSheenRoughnessInTexture));
	CHECK((Near(shifted.m_SheenTexture.m_Scale[0], 1.0f) && shifted.m_SheenTexture.m_Image >= 2));
	CHECK(HasWarning(report, "different UV sets, transforms or samplers"));
}

TEST_CASE("ImportPacksSeparateTransmissionAndThicknessTextures")
{
	render::ModelAsset model;
	render::GLTFReport report;
	REQUIRE(ImportText(SeparateTexturesGLTF(), model, report));
	const render::ModelMaterial& glass = model.m_Materials[1];
	CHECK((glass.m_IsTransmissionInTexture && glass.m_IsThicknessInTexture));
	REQUIRE(glass.m_TransmissionTexture.m_Image >= 2);
	const render::ModelImage& packed = model.m_Images[glass.m_TransmissionTexture.m_Image];
	CHECK(!packed.m_IsSrgb);
	REQUIRE((packed.m_Width == 2 && packed.m_Height == 2 && packed.m_Rgba.size() == RAMP_TEXELS * 4));

	const render::ModelImage& ramp = model.m_Images[0];

	// red (transmission) and the rest from the transmission image, green (thickness) from the thickness image
	for (u32 texel = 0; texel < RAMP_TEXELS; ++texel)
	{
		CAPTURE(texel);
		CHECK(packed.m_Rgba[texel * 4] == ramp.m_Rgba[texel * 4]);
		CHECK(packed.m_Rgba[texel * 4 + 1] == ONE_TEXEL_GREEN);
		CHECK(packed.m_Rgba[texel * 4 + 3] == ramp.m_Rgba[texel * 4 + 3]);
	}

	// The transmission pass reads both maps from the one slot, and the sheen colour map as well.
	CHECK
	(
		FeaturesOf(glass) ==
		(render::PBR_FEATURE_TRANSMISSION | render::PBR_FEATURE_TRANSMISSION_MAP | render::PBR_FEATURE_THICKNESS_MAP |
		 render::PBR_FEATURE_SHEEN | render::PBR_FEATURE_SHEEN_COLOR_MAP)
	);

	// A thickness texture alone: the slot holds only the green part, the transmission is its factor.
	render::ModelMaterial thicknessOnly = glass;
	thicknessOnly.m_IsTransmissionInTexture = false;
	CHECK((FeaturesOf(thicknessOnly) & render::PBR_FEATURE_TRANSMISSION_MAP) == 0);
	CHECK((FeaturesOf(thicknessOnly) & render::PBR_FEATURE_THICKNESS_MAP) != 0);
}
