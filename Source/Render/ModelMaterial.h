// Source/Render/ModelMaterial.h
// The material of a loaded model as plain, reflected data (host-free): glTF metallic-roughness plus the extensions the renderer
// understands (KHR_texture_transform, KHR_materials_emissive_strength / ior / specular / clearcoat / transmission / volume) and the texture samplers.
// Every struct here carries metagen tags, so the inspector and the JSON code read them without hand-written lists.
// The GPU mirror of a material (the constants PBR.hlsl reads) is PBRConstants.h.

#pragma once

#include <string>

#include "Core/BasicTypes.h"
#include "Reflect/MetaTags.h"

namespace render
{
	inline constexpr u32 NO_MODEL_INDEX = 0xffffffffu;
	inline constexpr f32 DEFAULT_IOR = 1.5f; // KHR_materials_ior default (reflectance 0.04)
	// KHR_materials_ior: an index of 0 marks an asset converted from specular-glossiness. The Fresnel term is 1, so the specular
	// colour is the reflected colour, and refraction takes the index as infinite (REFRACTION_IOR_WHEN_ZERO).
	inline constexpr f32 SPECULAR_GLOSSINESS_IOR = 0.0f;
	inline constexpr f32 REFRACTION_IOR_WHEN_ZERO = 1.0e6f;
	inline constexpr f32 DEFAULT_ALPHA_CUTOFF = 0.5f; // glTF default
	// KHR_materials_volume: attenuationDistance when the file gives none (light is never absorbed). The largest finite float, as the
	// glTF importer library stores "infinity", so the value survives the float constants of the shader.
	inline constexpr f32 NO_ATTENUATION_DISTANCE = 3.402823466e+38f;

	META_ENUM()
	enum class AlphaMode : u8
	{
		OPAQUE_SURFACE,
		MASK, // pixels below the cutoff are discarded
		BLEND, // alpha blended in the sorted transparent pass
	};

	META_ENUM()
	enum class SamplerWrap : u8
	{
		REPEAT,
		MIRRORED_REPEAT,
		CLAMP_TO_EDGE,
	};

	META_ENUM()
	enum class SamplerFilter : u8
	{
		NEAREST,
		LINEAR,
	};

	// A glTF sampler. The default is what a texture without a sampler gets (the specification leaves it open; repeat and linear).
	META_STRUCT(inspect)

	struct ModelSampler
	{
		SamplerWrap m_WrapU = SamplerWrap::REPEAT;
		SamplerWrap m_WrapV = SamplerWrap::REPEAT;
		SamplerFilter m_MagFilter = SamplerFilter::LINEAR;
		SamplerFilter m_MinFilter = SamplerFilter::LINEAR;
		SamplerFilter m_MipFilter = SamplerFilter::LINEAR;

		META_PROPERTY(tooltip = "false: the sampler never reads below mip level 0 (glTF NEAREST / LINEAR minification filters)")
		bool m_UsesMips = true;
	};

	// One texture of a material: which image, which sampler, which UV set, and the KHR_texture_transform of the slot.
	// The transform maps uv to  [cos*sx, sin*sy; -sin*sx, cos*sy] * uv + offset  (the glTF matrix T * R * S).
	META_STRUCT(inspect)

	struct ModelTextureSlot
	{
		// index into ModelAsset::m_Images, NO_MODEL_INDEX = the slot's default texture
		u32 m_Image = NO_MODEL_INDEX;
		// index into ModelAsset::m_Samplers, NO_MODEL_INDEX = the default sampler
		u32 m_Sampler = NO_MODEL_INDEX;
		// UV set: 0 or 1 (KHR_texture_transform may override the material's own choice)
		u32 m_TexCoord = 0;
		f32 m_Offset[2] = { 0.0f, 0.0f };

		META_PROPERTY
		(
			ui.drag,
			min = -6.2831853f,
			max = 6.2831853f,
			step = 0.01f,
			tooltip = "Counter-clockwise rotation in radians"
		)
		f32 m_Rotation = 0.0f;
		f32 m_Scale[2] = { 1.0f, 1.0f };
	};

	// glTF material. Every colour is linear.
	META_STRUCT(inspect)

	struct ModelMaterial
	{
		std::string m_Name;
		f32 m_BaseColor[4] = { 1.0f, 1.0f, 1.0f, 1.0f };
		f32 m_Metallic = 1.0f;
		f32 m_Roughness = 1.0f;
		f32 m_Emissive[3] = {};

		META_PROPERTY(min = 0.0f, tooltip = "KHR_materials_emissive_strength: multiplies the emissive factor")
		f32 m_EmissiveStrength = 1.0f;
		f32 m_NormalScale = 1.0f;
		f32 m_OcclusionStrength = 1.0f;
		f32 m_AlphaCutoff = DEFAULT_ALPHA_CUTOFF;
		AlphaMode m_AlphaMode = AlphaMode::OPAQUE_SURFACE;
		bool m_IsDoubleSided = false;

		META_PROPERTY
		(
			min = 1.0f,
			max = 3.0f,
			tooltip = "KHR_materials_ior: index of refraction, sets the reflectance of non-metals"
		)
		f32 m_Ior = DEFAULT_IOR;

		META_PROPERTY(min = 0.0f, max = 1.0f, tooltip = "KHR_materials_specular: strength of the dielectric reflection")
		f32 m_SpecularFactor = 1.0f;
		// KHR_materials_specular colour of the dielectric reflection
		f32 m_SpecularColor[3] =
		{
			1.0f,
			1.0f,
			1.0f,
		};

		META_PROPERTY(min = 0.0f, max = 1.0f, tooltip = "KHR_materials_clearcoat: weight of the glossy top layer")
		f32 m_ClearcoatFactor = 0.0f;

		META_PROPERTY(min = 0.0f, max = 1.0f, tooltip = "Roughness of the clearcoat layer")
		f32 m_ClearcoatRoughness = 0.0f;
		f32 m_ClearcoatNormalScale = 1.0f;

		META_PROPERTY
		(
			min = 0.0f,
			max = 1.0f,
			tooltip = "KHR_materials_transmission: share of the light that passes through the surface instead of being diffused"
		)
		f32 m_TransmissionFactor = 0.0f;

		META_PROPERTY
		(
			min = 0.0f,
			tooltip = "KHR_materials_volume: thickness of the volume behind the surface, in model units (0 = a thin surface)"
		)
		f32 m_ThicknessFactor = 0.0f;

		META_PROPERTY
		(
			min = 0.0f,
			tooltip = "KHR_materials_volume: distance at which light passing through is tinted by the attenuation colour"
		)
		f32 m_AttenuationDistance = NO_ATTENUATION_DISTANCE;
		// KHR_materials_volume: colour light has after attenuationDistance
		f32 m_AttenuationColor[3] =
		{
			1.0f,
			1.0f,
			1.0f,
		};

		// KHR_materials_sheen: colour of the sheen layer (cloth, velvet); black = no sheen layer
		f32 m_SheenColor[3] =
		{
			0.0f,
			0.0f,
			0.0f,
		};

		META_PROPERTY(min = 0.0f, max = 1.0f, tooltip = "KHR_materials_sheen: roughness of the sheen layer")
		f32 m_SheenRoughness = 0.0f;
		// m_SheenTexture holds the sheen colour (rgb, sRGB) and/or the sheen roughness (alpha). glTF stores them in one image as a
		// rule; a file with two different images gets one packed image (the colour image's rgb, the roughness image's alpha).
		bool m_IsSheenColorInTexture = false;
		bool m_IsSheenRoughnessInTexture = false;
		// m_TransmissionTexture holds the transmission (red, KHR_materials_transmission) and/or the thickness (green,
		// KHR_materials_volume), packed into one image like the sheen when the file names two, so the transmission pass has a
		// sampler register left for the sheen texture (PBRConstants.h).
		bool m_IsTransmissionInTexture = false;
		bool m_IsThicknessInTexture = false;

		ModelTextureSlot m_BaseColorTexture; // sRGB
		ModelTextureSlot m_MetallicRoughnessTexture; // green = roughness, blue = metallic
		ModelTextureSlot m_NormalTexture;
		ModelTextureSlot m_OcclusionTexture; // red
		ModelTextureSlot m_EmissiveTexture; // sRGB
		ModelTextureSlot m_SpecularTexture; // KHR_materials_specular, alpha = strength
		ModelTextureSlot m_SpecularColorTexture; // sRGB
		ModelTextureSlot m_ClearcoatTexture; // red
		ModelTextureSlot m_ClearcoatRoughnessTexture; // green
		ModelTextureSlot m_ClearcoatNormalTexture;
		// KHR_materials_transmission red, KHR_materials_volume thickness green
		ModelTextureSlot m_TransmissionTexture;
		ModelTextureSlot m_SheenTexture; // KHR_materials_sheen: rgb colour (sRGB), alpha roughness
	};

	// The 2 x 3 matrix of a slot's texture transform, row-major: u' = m[0] u + m[1] v + m[2], v' = m[3] u + m[4] v + m[5].
	void TextureTransformMatrix(const ModelTextureSlot& slot, f32 (&matrix)[6]);

	// Reflectance at normal incidence of a dielectric with index of refraction `ior`: ((ior - 1) / (ior + 1))^2.
	f32 DielectricF0FromIor(f32 ior);
} // namespace render
