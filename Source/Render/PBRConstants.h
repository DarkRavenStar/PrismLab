// Source/Render/PBRConstants.h
// The fragment constants of one glTF material as the PBR shader reads them, and the packing from a ModelMaterial.
//
// Layout:
//   - The shader side is Shaders/PBR.hlsl, struct MaterialConstants.
//   - This struct is the one definition on the C++ side.
//   - The HLSL mirror in PBR.hlsl lists the same members in the same order.
//   - The static_asserts below pin every offset and the size to what DXC lays out for it (float4 members, 16-byte aligned).
//
// The packing is host-free, tested on every compiler.

#pragma once

#include <cstddef>

#include "ModelMaterial.h"

#include "Core/BasicTypes.h"

namespace render
{
	// The texture slots of a material, in the order the shader samples them. Slots 0..4 are the glTF core textures and keep the
	// register numbers t0..t4; the environment owns t5..t7 (PBRLighting.hlsli); the extension textures follow from t8.
	enum PBRTextureSlot : u32
	{
		PBR_SLOT_BASE_COLOR,
		PBR_SLOT_METALLIC_ROUGHNESS,
		PBR_SLOT_NORMAL,
		PBR_SLOT_OCCLUSION,
		PBR_SLOT_EMISSIVE,
		PBR_SLOT_SPECULAR,
		PBR_SLOT_SPECULAR_COLOR,
		PBR_SLOT_CLEARCOAT,
		PBR_SLOT_CLEARCOAT_ROUGHNESS,
		PBR_SLOT_CLEARCOAT_NORMAL,
		// transmission red, thickness green (one slot: the importer packs two images into one, ModelMaterial.h)
		PBR_SLOT_TRANSMISSION,
		PBR_SLOT_SHEEN, // KHR_materials_sheen: rgb colour, alpha roughness
		PBR_TEXTURE_SLOT_COUNT,
	};

	// t5 specular cube, t6 BRDF table, t7 shadow map
	inline constexpr u32 PBR_ENVIRONMENT_FIRST_REGISTER = 5;
	inline constexpr u32 PBR_ENVIRONMENT_REGISTER_COUNT = 3;
	inline constexpr u32 PBR_CORE_TEXTURE_COUNT = 5;
	// Fragment sampler count of the model pixel shader: registers t0..t14.
	inline constexpr u32 PBR_MODEL_SAMPLER_COUNT = PBR_TEXTURE_SLOT_COUNT + PBR_ENVIRONMENT_REGISTER_COUNT;
	inline constexpr u32 PBR_MAX_FRAGMENT_SAMPLERS = 16; // SDL GPU's limit per shader stage
	// The transmission pixel shader reads every material texture (the sheen too) and, after them, the mipped copy of the opaque
	// scene (t15): one register more than the model shader, the most SDL GPU allows in one stage.
	inline constexpr u32 PBR_SCENE_COLOR_REGISTER = PBR_MODEL_SAMPLER_COUNT;
	inline constexpr u32 PBR_TRANSMISSION_SAMPLER_COUNT = PBR_MODEL_SAMPLER_COUNT + 1;
	static_assert(PBR_TRANSMISSION_SAMPLER_COUNT <= PBR_MAX_FRAGMENT_SAMPLERS);
	// m_EmissiveCutoff[3] of a material without alpha testing
	inline constexpr f32 NO_ALPHA_TEST = -1.0f;

	// Register (and sampler binding index) of a material texture slot.
	constexpr u32 PBRRegisterOfSlot(u32 slot)
	{
		return slot < PBR_CORE_TEXTURE_COUNT ? slot : slot + PBR_ENVIRONMENT_REGISTER_COUNT;
	}

	// The parts of a material the pixel shader has to work for, one bit each, stored in PBRMaterialConstants::m_Dielectric[3].
	// With a bit clear PBR.hlsl (which declares the same constants) skips the texture samples and the tangent frame of that part.
	inline constexpr u32 PBR_FEATURE_NORMAL_MAP = 1; // the normal slot names an image
	// the specular strength or the specular colour slot names an image
	inline constexpr u32 PBR_FEATURE_SPECULAR = 2;
	inline constexpr u32 PBR_FEATURE_CLEARCOAT = 4; // the clearcoat factor is above 0
	// clearcoat, and the clearcoat normal slot names an image
	inline constexpr u32 PBR_FEATURE_CLEARCOAT_NORMAL = 8;
	// the transmission factor is above 0: drawn by the transmission pass
	inline constexpr u32 PBR_FEATURE_TRANSMISSION = 16;
	// the sheen colour is not black: the sheen layer is shaded
	inline constexpr u32 PBR_FEATURE_SHEEN = 32;
	// sheen, and the sheen slot's rgb is the colour
	inline constexpr u32 PBR_FEATURE_SHEEN_COLOR_MAP = 64;
	// sheen, and the sheen slot's alpha is the roughness
	inline constexpr u32 PBR_FEATURE_SHEEN_ROUGHNESS_MAP = 128;
	// the transmission slot's red is the transmission (otherwise the factor alone)
	inline constexpr u32 PBR_FEATURE_TRANSMISSION_MAP = 256;
	// the transmission slot's green is the thickness (otherwise the factor alone)
	inline constexpr u32 PBR_FEATURE_THICKNESS_MAP = 512;
	// drawn without culling: the back of a triangle can be seen, and is lit by the opposite normal
	inline constexpr u32 PBR_FEATURE_DOUBLE_SIDED = 1024;

	struct PBRMaterialConstants
	{
		f32 m_BaseColor[4];
		f32 m_MetalRoughNormalOcclusion[4]; // metallic, roughness, normal scale, occlusion strength
		// rgb emissive factor x emissive strength, alpha cutoff (NO_ALPHA_TEST = none)
		f32 m_EmissiveCutoff[4];
		// reflectance at normal incidence from the IOR, specular factor, 1 = BLEND (alpha is written), feature bits (u32
		// stored in the float)
		f32 m_Dielectric[4];
		f32 m_SpecularColor[4]; // rgb
		f32 m_Clearcoat[4]; // factor, roughness, normal scale, UV set bits stored as a float
		// transmission factor, thickness factor, attenuation distance, index of refraction
		f32 m_Transmission[4];
		f32 m_Attenuation[4]; // rgb attenuation colour (KHR_materials_volume), unused
		f32 m_Sheen[4]; // rgb sheen colour, sheen roughness (KHR_materials_sheen)
		f32 m_UvMatrix[PBR_TEXTURE_SLOT_COUNT][4]; // per slot: (m0, m1, m3, m4)
		f32 m_UvTranslation[(PBR_TEXTURE_SLOT_COUNT + 1) / 2][4]; // two (tx, ty) pairs per float4
	};

	static_assert(offsetof(PBRMaterialConstants, m_MetalRoughNormalOcclusion) == 16);
	static_assert(offsetof(PBRMaterialConstants, m_EmissiveCutoff) == 32);
	static_assert(offsetof(PBRMaterialConstants, m_Dielectric) == 48);
	static_assert(offsetof(PBRMaterialConstants, m_SpecularColor) == 64);
	static_assert(offsetof(PBRMaterialConstants, m_Clearcoat) == 80);
	static_assert(offsetof(PBRMaterialConstants, m_Transmission) == 96);
	static_assert(offsetof(PBRMaterialConstants, m_Attenuation) == 112);
	static_assert(offsetof(PBRMaterialConstants, m_Sheen) == 128);
	static_assert(offsetof(PBRMaterialConstants, m_UvMatrix) == 144);
	static_assert(offsetof(PBRMaterialConstants, m_UvTranslation) == 144 + PBR_TEXTURE_SLOT_COUNT * 16);
	static_assert(sizeof(PBRMaterialConstants) == 144 + PBR_TEXTURE_SLOT_COUNT * 16 + (PBR_TEXTURE_SLOT_COUNT + 1) / 2 * 16);

	// The reference belongs to material; an unknown slot selects its clearcoat normal texture.
	const ModelTextureSlot& PBRSlotOf(const ModelMaterial& material, u32 slot);

	// Fills every member from the material (factors, IOR to reflectance, emissive strength, alpha mode, feature bits,
	// per-slot UV transform).
	PBRMaterialConstants PackPBRMaterial(const ModelMaterial& material);
} // namespace render
