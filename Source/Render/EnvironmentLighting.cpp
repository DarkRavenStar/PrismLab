// Source/Render/EnvironmentLighting.cpp

#include "EnvironmentLighting.h"

#include <cmath>
#include <vector>

#include "Core/Log.h"

namespace
{

	// Packs one face of float RGBA texels (the fourth float is not stored) into one RG11B10F word per texel.
	void PackSpecularFace(const f32* source, std::vector<u32>& packed)
	{
		for (size_t i = 0; i < packed.size(); ++i)
		{
			packed[i] = render::PackRg11B10(source[i * 4 + 0], source[i * 4 + 1], source[i * 4 + 2]);
		}
	}
} // namespace

namespace render
{
	// Identity is retained if the input is singular or non-finite.
	core::Mat4 InvertMatrix(const core::Mat4& matrix)
	{
		core::Mat4 inverse;

		if (!core::Inverse(matrix, inverse))
		{
			return core::Mat4{};
		}

		return inverse;
	}

	void DestroyEnvironmentTextures(Device& device, EnvironmentTextures& textures)
	{
		DestroyTexture(device, textures.m_SpecularCube);
		DestroyTexture(device, textures.m_BackgroundCube);
		DestroyTexture(device, textures.m_BrdfLut);
		textures = {};
	}

	// The backdrop cube as half floats; false when it has data but did not create or upload.
	static bool UploadBackgroundCube(Device& device, const BakedIBL& ibl, EnvironmentTextures& textures)
	{
		const size_t neededFloatCount = static_cast<size_t>(CUBE_FACE_COUNT) * ibl.m_BackgroundSize * ibl.m_BackgroundSize * 4;
		const size_t backgroundFloatCount = ibl.m_Background.size();

		if (ibl.m_BackgroundSize == 0 || backgroundFloatCount < neededFloatCount)
		{
			return true;
		}

		bool isUploaded = true;
		// Half floats, not RG11B10F: a backdrop is seen close up, and the packed format's 5 to 6 mantissa bits show as bands
		// in a smooth sky.
		textures.m_BackgroundCube = CreateTexture
		(
			device,
			{
				.m_DebugName = "EnvironmentBackground",
				.m_Width = ibl.m_BackgroundSize,
				.m_Height = ibl.m_BackgroundSize,
				.m_Format = TextureFormat::RGBA16F,
				.m_Type = TextureType::TEXTURE_CUBE,
				.m_MipLevels = 1,
				.m_IsSampledOnly = true,
			}
		);

		const size_t backgroundFaceTexels = static_cast<size_t>(ibl.m_BackgroundSize) * ibl.m_BackgroundSize;
		std::vector<u16> backgroundHalf(backgroundFaceTexels * 4);

		for (u32 face = 0; face < CUBE_FACE_COUNT && !core::IsNullHandle(textures.m_BackgroundCube); ++face)
		{
			const f32* source = ibl.m_Background.data() + backgroundFaceTexels * 4 * face;

			for (size_t i = 0; i < backgroundHalf.size(); ++i)
			{
				backgroundHalf[i] = core::FloatToHalf(source[i]);
			}

			isUploaded = UploadToTextureLevel
						 (
							 device,
							 textures.m_BackgroundCube,
							 backgroundHalf.data(),
							 static_cast<u32>(backgroundHalf.size() * sizeof(u16)),
							 ibl.m_BackgroundSize,
							 ibl.m_BackgroundSize,
							 0,
							 face
						 ) &&
				isUploaded;
		}

		const bool isBackgroundNull = core::IsNullHandle(textures.m_BackgroundCube);

		return !isBackgroundNull && isUploaded;
	}

	// Every mip and face of the prefiltered specular cube, packed to RG11B10F.
	static bool UploadSpecularMips(Device& device, const BakedIBL& ibl, EnvironmentTextures& textures)
	{
		bool isUploaded = true;

		// one RG11B10F word per texel of a face; the source's fourth float is not stored
		std::vector<u32> packed;

		for (u32 mip = 0; mip < ibl.m_SpecularMipCount; ++mip)
		{
			const u32 size = SpecularMipSize(ibl, mip);
			const size_t faceTexels = static_cast<size_t>(size) * size;
			packed.resize(faceTexels);

			for (u32 face = 0; face < CUBE_FACE_COUNT; ++face)
			{
				const f32* source = ibl.m_PrefilteredSpecular.data() + SpecularMipOffset(ibl, mip) + faceTexels * 4 * face;

				PackSpecularFace(source, packed);

				const bool isFaceUploaded = UploadToTextureLevel
				(
					device,
					textures.m_SpecularCube,
					packed.data(),
					static_cast<u32>(packed.size() * sizeof(u32)),
					size,
					size,
					mip,
					face
				);

				isUploaded = isFaceUploaded && isUploaded;
			}
		}

		return isUploaded;
	}

	// The BRDF table as half floats.
	static bool UploadBRDFLut(Device& device, const BakedIBL& ibl, EnvironmentTextures& textures)
	{
		// scale and bias of each texel, the table's own layout
		std::vector<u16> half(ibl.m_BrdfLut.size());

		for (size_t i = 0; i < half.size(); ++i)
		{
			half[i] = core::FloatToHalf(ibl.m_BrdfLut[i]);
		}

		return UploadToTextureLevel
		(
			device,
			textures.m_BrdfLut,
			half.data(),
			static_cast<u32>(half.size() * sizeof(u16)),
			ibl.m_LutSize,
			ibl.m_LutSize,
			0,
			0
		);
	}

	bool CreateEnvironmentTextures(Device& device, const BakedIBL& ibl, EnvironmentTextures& textures)
	{
		// the uploads read the vectors by the dimensions: refuse a bake whose vectors are not that long
		if (!IsValidBakedIBL(ibl))
		{
			CORE_LOG_ERROR("render: the baked environment's tables do not match its sizes");

			return false;
		}

		textures.m_SpecularCube = CreateTexture
		(
			device,
			{
				.m_DebugName = "EnvironmentSpecular",
				.m_Width = ibl.m_SpecularSize,
				.m_Height = ibl.m_SpecularSize,
				.m_Format = TextureFormat::RG11B10F,
				.m_Type = TextureType::TEXTURE_CUBE,
				.m_MipLevels = ibl.m_SpecularMipCount,
				.m_IsSampledOnly = true,
			}
		);

		textures.m_BrdfLut = CreateTexture
		(
			device,
			{
				.m_DebugName = "BrdfTable",
				.m_Width = ibl.m_LutSize,
				.m_Height = ibl.m_LutSize,
				.m_Format = TextureFormat::RG16F,
				.m_IsSampledOnly = true,
			}
		);

		const bool isSpecularNull = core::IsNullHandle(textures.m_SpecularCube);
		const bool isLutNull = core::IsNullHandle(textures.m_BrdfLut);

		if (isSpecularNull || isLutNull)
		{
			DestroyEnvironmentTextures(device, textures);

			return false;
		}

		const bool isFrameStarted = BeginFrame(device);

		if (!isFrameStarted)
		{
			DestroyEnvironmentTextures(device, textures);

			return false;
		}

		bool isUploaded = UploadBackgroundCube(device, ibl, textures);
		isUploaded = UploadSpecularMips(device, ibl, textures) && isUploaded;
		isUploaded = UploadBRDFLut(device, ibl, textures) && isUploaded;
		const bool isSubmitted = EndFrame(device, {}, nullptr);

		if (!isUploaded || !isSubmitted)
		{
			CORE_LOG_ERROR("render: the environment's textures did not reach the GPU");
			DestroyEnvironmentTextures(device, textures);

			return false;
		}

		return true;
	}
} // namespace render
