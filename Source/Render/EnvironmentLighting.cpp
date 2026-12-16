// Source/Render/EnvironmentLighting.cpp
#include "EnvironmentLighting.h"

#include <cmath>
#include <vector>

#include "Core/Log.h"

namespace render
{
	// Inverse of a general 4x4 matrix (row-major) by cofactors; the identity when singular.
	core::Mat4 InvertMatrix(const core::Mat4& m)
	{
		const f32* a = m.m_Values;
		f32 inverse[16];
		inverse[0] = a[5] * a[10] * a[15] - a[5] * a[11] * a[14] - a[9] * a[6] * a[15] +
			a[9] * a[7] * a[14] + a[13] * a[6] * a[11] - a[13] * a[7] * a[10];
		inverse[4] = -a[4] * a[10] * a[15] + a[4] * a[11] * a[14] + a[8] * a[6] * a[15] -
			a[8] * a[7] * a[14] - a[12] * a[6] * a[11] + a[12] * a[7] * a[10];
		inverse[8] = a[4] * a[9] * a[15] - a[4] * a[11] * a[13] - a[8] * a[5] * a[15] +
			a[8] * a[7] * a[13] + a[12] * a[5] * a[11] - a[12] * a[7] * a[9];
		inverse[12] = -a[4] * a[9] * a[14] + a[4] * a[10] * a[13] + a[8] * a[5] * a[14] -
			a[8] * a[6] * a[13] - a[12] * a[5] * a[10] + a[12] * a[6] * a[9];
		inverse[1] = -a[1] * a[10] * a[15] + a[1] * a[11] * a[14] + a[9] * a[2] * a[15] -
			a[9] * a[3] * a[14] - a[13] * a[2] * a[11] + a[13] * a[3] * a[10];
		inverse[5] = a[0] * a[10] * a[15] - a[0] * a[11] * a[14] - a[8] * a[2] * a[15] +
			a[8] * a[3] * a[14] + a[12] * a[2] * a[11] - a[12] * a[3] * a[10];
		inverse[9] = -a[0] * a[9] * a[15] + a[0] * a[11] * a[13] + a[8] * a[1] * a[15] -
			a[8] * a[3] * a[13] - a[12] * a[1] * a[11] + a[12] * a[3] * a[9];
		inverse[13] = a[0] * a[9] * a[14] - a[0] * a[10] * a[13] - a[8] * a[1] * a[14] +
			a[8] * a[2] * a[13] + a[12] * a[1] * a[10] - a[12] * a[2] * a[9];
		inverse[2] = a[1] * a[6] * a[15] - a[1] * a[7] * a[14] - a[5] * a[2] * a[15] +
			a[5] * a[3] * a[14] + a[13] * a[2] * a[7] - a[13] * a[3] * a[6];
		inverse[6] = -a[0] * a[6] * a[15] + a[0] * a[7] * a[14] + a[4] * a[2] * a[15] -
			a[4] * a[3] * a[14] - a[12] * a[2] * a[7] + a[12] * a[3] * a[6];
		inverse[10] = a[0] * a[5] * a[15] - a[0] * a[7] * a[13] - a[4] * a[1] * a[15] +
			a[4] * a[3] * a[13] + a[12] * a[1] * a[7] - a[12] * a[3] * a[5];
		inverse[14] = -a[0] * a[5] * a[14] + a[0] * a[6] * a[13] + a[4] * a[1] * a[14] -
			a[4] * a[2] * a[13] - a[12] * a[1] * a[6] + a[12] * a[2] * a[5];
		inverse[3] = -a[1] * a[6] * a[11] + a[1] * a[7] * a[10] + a[5] * a[2] * a[11] -
			a[5] * a[3] * a[10] - a[9] * a[2] * a[7] + a[9] * a[3] * a[6];
		inverse[7] = a[0] * a[6] * a[11] - a[0] * a[7] * a[10] - a[4] * a[2] * a[11] +
			a[4] * a[3] * a[10] + a[8] * a[2] * a[7] - a[8] * a[3] * a[6];
		inverse[11] = -a[0] * a[5] * a[11] + a[0] * a[7] * a[9] + a[4] * a[1] * a[11] -
			a[4] * a[3] * a[9] - a[8] * a[1] * a[7] + a[8] * a[3] * a[5];
		inverse[15] = a[0] * a[5] * a[10] - a[0] * a[6] * a[9] - a[4] * a[1] * a[10] +
			a[4] * a[2] * a[9] + a[8] * a[1] * a[6] - a[8] * a[2] * a[5];
		const f32 determinant =
			a[0] * inverse[0] + a[1] * inverse[4] + a[2] * inverse[8] + a[3] * inverse[12];
		core::Mat4 out;

		if (std::fabs(determinant) < 1e-20f)
		{
			return out;
		}

		for (u32 i = 0; i < 16; ++i)
		{
			out.m_Values[i] = inverse[i] / determinant;
		}

		return out;
	}

	void DestroyEnvironmentTextures(Device& device, EnvironmentTextures& textures)
	{
		DestroyTexture(device, textures.m_SpecularCube);
		DestroyTexture(device, textures.m_BackgroundCube);
		DestroyTexture(device, textures.m_BrdfLut);
		textures = {};
	}

	// The backdrop cube as half floats; false when it has data but did not create or upload.
	static bool UploadBackgroundCube(
		Device& device,
		const BakedIBL& ibl,
		EnvironmentTextures& textures
	)
	{
		if (ibl.m_BackgroundSize == 0 ||
			ibl.m_Background.size() < static_cast<size_t>(CUBE_FACE_COUNT) * ibl.m_BackgroundSize *
					ibl.m_BackgroundSize * 4)
		{
			return true;
		}

		bool isUploaded = true;
		// Half floats, not RG11B10F: a backdrop is seen close up, and the packed format's 5 to 6 mantissa bits show as bands
		// in a smooth sky.
		textures.m_BackgroundCube = CreateTexture
		(
			device,
			{ .m_DebugName = "EnvironmentBackground",
			  .m_Width = ibl.m_BackgroundSize,
			  .m_Height = ibl.m_BackgroundSize,
			  .m_Format = TextureFormat::RGBA16F,
			  .m_Type = TextureType::TEXTURE_CUBE,
			  .m_MipLevels = 1,
			  .m_IsSampledOnly = true }
		);

		const size_t backgroundFaceTexels =
			static_cast<size_t>(ibl.m_BackgroundSize) * ibl.m_BackgroundSize;
		std::vector<u16> backgroundHalf(backgroundFaceTexels * 4);

		for (u32 face = 0; face < CUBE_FACE_COUNT && !core::IsNullHandle(textures.m_BackgroundCube);
			 ++face)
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

		return !core::IsNullHandle(textures.m_BackgroundCube) && isUploaded;
	}

	// Every mip and face of the prefiltered specular cube, packed to RG11B10F.
	static bool UploadSpecularMips(
		Device& device,
		const BakedIBL& ibl,
		EnvironmentTextures& textures
	)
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
				const f32* source = ibl.m_PrefilteredSpecular.data() + SpecularMipOffset(ibl, mip) +
					faceTexels * 4 * face;

				for (size_t i = 0; i < faceTexels; ++i)
				{
					packed[i] =
						PackRg11B10(source[i * 4 + 0], source[i * 4 + 1], source[i * 4 + 2]);
				}

				isUploaded = UploadToTextureLevel
							 (
								 device,
								 textures.m_SpecularCube,
								 packed.data(),
								 static_cast<u32>(packed.size() * sizeof(u32)),
								 size,
								 size,
								 mip,
								 face
							 ) &&
					isUploaded;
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

	bool CreateEnvironmentTextures(
		Device& device,
		const BakedIBL& ibl,
		EnvironmentTextures& textures
	)
	{
		textures.m_SpecularCube = CreateTexture
		(
			device,
			{ .m_DebugName = "EnvironmentSpecular",
			  .m_Width = ibl.m_SpecularSize,
			  .m_Height = ibl.m_SpecularSize,
			  .m_Format = TextureFormat::RG11B10F,
			  .m_Type = TextureType::TEXTURE_CUBE,
			  .m_MipLevels = ibl.m_SpecularMipCount,
			  .m_IsSampledOnly = true }
		);

		textures.m_BrdfLut = CreateTexture
		(
			device,
			{ .m_DebugName = "BrdfTable",
			  .m_Width = ibl.m_LutSize,
			  .m_Height = ibl.m_LutSize,
			  .m_Format = TextureFormat::RG16F,
			  .m_IsSampledOnly = true }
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
