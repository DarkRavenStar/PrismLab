// Source/Render/PBRConstants.cpp

#include "PBRConstants.h"

#include <bit>
#include <cstring>

namespace
{
	u32 PBRFeaturesOf(const render::ModelMaterial& material)
	{
		u32 features = material.m_IsDoubleSided ? render::PBR_FEATURE_DOUBLE_SIDED : 0;

		if (material.m_NormalTexture.m_Image != render::NO_MODEL_INDEX)
		{
			features |= render::PBR_FEATURE_NORMAL_MAP;
		}

		if (material.m_SpecularTexture.m_Image != render::NO_MODEL_INDEX ||
			material.m_SpecularColorTexture.m_Image != render::NO_MODEL_INDEX)
		{
			features |= render::PBR_FEATURE_SPECULAR;
		}

		if (material.m_ClearcoatFactor > 0.0f)
		{
			features |= render::PBR_FEATURE_CLEARCOAT;

			if (material.m_ClearcoatNormalTexture.m_Image != render::NO_MODEL_INDEX)
			{
				features |= render::PBR_FEATURE_CLEARCOAT_NORMAL;
			}
		}

		if (material.m_TransmissionFactor > 0.0f)
		{
			features |= render::PBR_FEATURE_TRANSMISSION;
			const bool hasImage = material.m_TransmissionTexture.m_Image != render::NO_MODEL_INDEX;

			if (hasImage && material.m_IsTransmissionInTexture)
			{
				features |= render::PBR_FEATURE_TRANSMISSION_MAP;
			}

			if (hasImage && material.m_IsThicknessInTexture)
			{
				features |= render::PBR_FEATURE_THICKNESS_MAP;
			}
		}

		const f32* sheen = material.m_SheenColor;

		if (sheen[0] > 0.0f || sheen[1] > 0.0f || sheen[2] > 0.0f)
		{
			features |= render::PBR_FEATURE_SHEEN;
			const bool hasImage = material.m_SheenTexture.m_Image != render::NO_MODEL_INDEX;

			if (hasImage && material.m_IsSheenColorInTexture)
			{
				features |= render::PBR_FEATURE_SHEEN_COLOR_MAP;
			}

			if (hasImage && material.m_IsSheenRoughnessInTexture)
			{
				features |= render::PBR_FEATURE_SHEEN_ROUGHNESS_MAP;
			}
		}

		return features;
	}
} // namespace

namespace render
{
	const ModelTextureSlot& PBRSlotOf(const ModelMaterial& material, u32 slot)
	{
		switch (slot)
		{
			case PBR_SLOT_BASE_COLOR: return material.m_BaseColorTexture;
			case PBR_SLOT_METALLIC_ROUGHNESS: return material.m_MetallicRoughnessTexture;
			case PBR_SLOT_NORMAL: return material.m_NormalTexture;
			case PBR_SLOT_OCCLUSION: return material.m_OcclusionTexture;
			case PBR_SLOT_EMISSIVE: return material.m_EmissiveTexture;
			case PBR_SLOT_SPECULAR: return material.m_SpecularTexture;
			case PBR_SLOT_SPECULAR_COLOR: return material.m_SpecularColorTexture;
			case PBR_SLOT_CLEARCOAT: return material.m_ClearcoatTexture;
			case PBR_SLOT_CLEARCOAT_ROUGHNESS: return material.m_ClearcoatRoughnessTexture;
			case PBR_SLOT_TRANSMISSION: return material.m_TransmissionTexture;
			case PBR_SLOT_SHEEN: return material.m_SheenTexture;
			default: return material.m_ClearcoatNormalTexture;
		}
	}

	PBRMaterialConstants PackPBRMaterial(const ModelMaterial& material)
	{
		PBRMaterialConstants constants = {};
		std::memcpy(constants.m_BaseColor, material.m_BaseColor, sizeof constants.m_BaseColor);
		constants.m_MetalRoughNormalOcclusion[0] = material.m_Metallic;
		constants.m_MetalRoughNormalOcclusion[1] = material.m_Roughness;
		constants.m_MetalRoughNormalOcclusion[2] = material.m_NormalScale;
		constants.m_MetalRoughNormalOcclusion[3] = material.m_OcclusionStrength;

		for (u32 c = 0; c < 3; ++c)
		{
			constants.m_EmissiveCutoff[c] = material.m_Emissive[c] * material.m_EmissiveStrength;
		}

    // Only MASK tests alpha; OPAQUE ignores the texture's alpha, BLEND blends instead.
		constants.m_EmissiveCutoff[3] = material.m_AlphaMode == AlphaMode::MASK ? material.m_AlphaCutoff : NO_ALPHA_TEST;
		constants.m_Dielectric[0] = DielectricF0FromIor(material.m_Ior);
		constants.m_Dielectric[1] = material.m_SpecularFactor;
		constants.m_Dielectric[2] = material.m_AlphaMode == AlphaMode::BLEND ? 1.0f : 0.0f;
		// The bits travel as they are: nothing computes with this float, the shader reads it back with asuint.
		constants.m_Dielectric[3] = std::bit_cast<f32>(PBRFeaturesOf(material));
		std::memcpy(constants.m_SpecularColor, material.m_SpecularColor, sizeof material.m_SpecularColor);

		constants.m_Clearcoat[0] = material.m_ClearcoatFactor;
		constants.m_Clearcoat[1] = material.m_ClearcoatRoughness;
		constants.m_Clearcoat[2] = material.m_ClearcoatNormalScale;
		constants.m_Transmission[0] = material.m_TransmissionFactor;
		constants.m_Transmission[1] = material.m_ThicknessFactor;
		constants.m_Transmission[2] = material.m_AttenuationDistance;
		constants.m_Transmission[3] = material.m_Ior == SPECULAR_GLOSSINESS_IOR ? REFRACTION_IOR_WHEN_ZERO : material.m_Ior;
		std::memcpy(constants.m_Attenuation, material.m_AttenuationColor, sizeof material.m_AttenuationColor);

		std::memcpy(constants.m_Sheen, material.m_SheenColor, sizeof material.m_SheenColor);
		constants.m_Sheen[3] = material.m_SheenRoughness;
		u32 uvSetBits = 0;

		for (u32 slot = 0; slot < PBR_TEXTURE_SLOT_COUNT; ++slot)
		{
			const ModelTextureSlot& texture = PBRSlotOf(material, slot);
			f32 matrix[6];
			TextureTransformMatrix(texture, matrix);
			f32* rows = constants.m_UvMatrix[slot];
			rows[0] = matrix[0];
			rows[1] = matrix[1];
			rows[2] = matrix[3];
			rows[3] = matrix[4];
			f32* translation = &constants.m_UvTranslation[slot / 2][(slot % 2) * 2];
			translation[0] = matrix[2];
			translation[1] = matrix[5];

			if (texture.m_TexCoord == 1)
			{
				uvSetBits |= 1u << slot;
			}
		}

		constants.m_Clearcoat[3] = std::bit_cast<f32>(uvSetBits);

		return constants;
	}
} // namespace render
