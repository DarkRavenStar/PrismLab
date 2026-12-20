// Source/Render/TextureCompression.cpp
// Format choice, role classification, mip chains and the per-level compression driver; see TextureCompression.h.

#include "TextureCompression.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <cmath>
#include <cstring>
#include <limits>

#include "MipFootprint.h"
#include "PBRConstants.h"
#include "TextureEncoders.h"

#include "Core/SRGBConversion.h"
#include "Jobs/JobSystem.h"

namespace
{
	constexpr u32 USE_COLOR = 1u << 0; // base colour or emissive
	constexpr u32 USE_DATA = 1u << 1; // metallic-roughness
	constexpr u32 USE_NORMAL = 1u << 2;
	constexpr u32 USE_OCCLUSION = 1u << 3;

	constexpr f32 CHANNEL_MAX = 255.0f;
	constexpr u32 CHANNEL_COUNT = 4;
	constexpr f64 IDENTICAL_PSNR = 99.0;

	u8 ToByte(f32 unit)
	{
		return static_cast<u8>(std::lround(std::clamp(unit, 0.0f, 1.0f) * CHANNEL_MAX));
	}

	// Adds the weighted footprint (`rows` x `columns`) of `source` into `sum`, per channel in [0, 1] (sRGB colour decoded to
	// linear light when `linearLight`).
	void AccumulateFootprint(
		const render::MipImage& source,
		const render::MipFootprint& rows,
		const render::MipFootprint& columns,
		bool linearLight,
		const std::array<f32, core::SRGB_DECODE_TABLE_SIZE>& decode,
		f32 (&sum)[CHANNEL_COUNT]
	)
	{
		for (u32 dy = 0; dy < rows.m_Count; ++dy)
		{
			for (u32 dx = 0; dx < columns.m_Count; ++dx)
			{
				const u32 sourceX = columns.m_First + dx;
				const u32 sourceY = rows.m_First + dy;
				const f32 weight = static_cast<f32>(rows.m_Weights[dy] * columns.m_Weights[dx]);

				const u8* texel = &source.m_Rgba[(static_cast<size_t>(sourceY) * source.m_Width + sourceX) * 4];

				for (u32 c = 0; c < CHANNEL_COUNT; ++c)
				{
					const bool decodeChannel = linearLight && c < 3;
					sum[c] += weight * (decodeChannel ? decode[texel[c]]
						: static_cast<f32>(texel[c]) / CHANNEL_MAX);
				}
			}
		}
	}

	// Rewrites the first three bytes of `destination` as the unit-length normal of the averaged stored values `average`; a
	// near-zero mean leaves the bytes as they are.
	void RenormalizeNormalTexel(const f32 (&average)[CHANNEL_COUNT], u8* destination)
	{
		f32 vector[3];

		for (u32 c = 0; c < 3; ++c)
		{
			// the mean of the stored values -> [-1, 1]
			vector[c] = average[c] * 2.0f - 1.0f;
		}

		const f32 length = std::sqrt(vector[0] * vector[0] + vector[1] * vector[1] + vector[2] * vector[2]);

		if (!(length > 1e-6f)) // also skips a NaN
		{
			return;
		}

		for (u32 c = 0; c < 3; ++c)
		{
			destination[c] = ToByte(vector[c] / length * 0.5f + 0.5f);
		}
	}

	// One level down: a box filter over each texel's footprint (MipFootprint.h), in linear light for sRGB colour,
	// renormalised for normals.
	render::MipImage Downsample(const render::MipImage& source, render::TextureRole role, bool isSrgb)
	{
		render::MipImage next;
		next.m_Width = std::max(1u, source.m_Width / 2);
		next.m_Height = std::max(1u, source.m_Height / 2);
		next.m_Rgba.resize(static_cast<size_t>(next.m_Width) * next.m_Height * CHANNEL_COUNT);
		const bool linearLight = isSrgb && role == render::TextureRole::COLOR;
		const std::array<f32, core::SRGB_DECODE_TABLE_SIZE>& decode = core::SRGBDecodeTable();

		for (u32 y = 0; y < next.m_Height; ++y)
		{
			const render::MipFootprint rows = render::GetMipFootprint(source.m_Height, y);

			for (u32 x = 0; x < next.m_Width; ++x)
			{
				const render::MipFootprint columns = render::GetMipFootprint(source.m_Width, x);
				f32 sum[CHANNEL_COUNT] = {};
				AccumulateFootprint(source, rows, columns, linearLight, decode, sum);

				const f32 totalWeight = static_cast<f32>(rows.m_TotalWeight * columns.m_TotalWeight);

				u8* destination = &next.m_Rgba[(static_cast<size_t>(y) * next.m_Width + x) * 4];
				f32 average[CHANNEL_COUNT];

				for (u32 c = 0; c < CHANNEL_COUNT; ++c)
				{
					average[c] = sum[c] / totalWeight;
					destination[c] = (linearLight && c < 3) ? core::LinearToSRGB8(average[c])
						: ToByte(average[c]);
				}

				if (role == render::TextureRole::NORMAL)
				{
					RenormalizeNormalTexel(average, destination);
				}
			}
		}

		return next;
	}

	// The encoder slot of the calling thread (TextureEncoderContexts): its scratch slot in the job system, or the last slot for
	// a thread that is not one of the system's (CurrentScratchSlot returns core::NO_SCRATCH_SLOT there).
	u32 CurrentEncoderSlot(const jobs::JobSystem* jobs, u32 slotCount)
	{
		if (jobs == nullptr)
		{
			return 0;
		}

		const u32 slot = jobs::CurrentScratchSlot(*jobs);

		return slot < slotCount - 1 ? slot : slotCount - 1;
	}

	// True once the caller asked for the compression to stop.
	bool IsCancelRequested(const render::CompressOptions& options)
	{
		return options.m_Cancel != nullptr && options.m_Cancel->load(std::memory_order_relaxed);
	}

	// Encodes one mip level into `destination` with the block codec, the block rows as parallel jobs. False when a row failed
	// to encode or the caller canceled meanwhile.
	bool EncodeLevelBlocks(
		render::TextureEncoderContexts& encoderContexts,
		u32 encoderSlotCount,
		const render::CompressOptions& options,
		render::TextureFormat format,
		const render::MipImage& mip,
		u8* destination
	)
	{
		const u32 blockRows = (mip.m_Height + render::TEXTURE_BLOCK_DIMENSION - 1) / render::TEXTURE_BLOCK_DIMENSION;
		const u32 blocksPerRow = (mip.m_Width + render::TEXTURE_BLOCK_DIMENSION - 1) / render::TEXTURE_BLOCK_DIMENSION;
		const size_t rowBytes = static_cast<size_t>(blocksPerRow) * render::GetTextureFormatInfo(format).m_BytesPerBlock;
		std::atomic<bool> allSucceeded{ true };
		const auto encodeRows = [&](u32 begin, u32 end, u32 chunk)
		{
			MARK_UNUSED(chunk);

			for (u32 row = begin; row < end && !IsCancelRequested(options); ++row)
			{
				const bool ok = render::EncodeBlockRows
				(
					encoderContexts,
					CurrentEncoderSlot(options.m_Jobs, encoderSlotCount),
					mip.m_Rgba.data(),
					mip.m_Width,
					mip.m_Height,
					row,
					1,
					destination + row * rowBytes
				);

				if (!ok)
				{
					allSucceeded.store(false);
				}
			}
		};

		jobs::ParallelFor(options.m_Jobs, "CompressTextureLevel", blockRows, render::BLOCK_ROWS_PER_JOB, encodeRows);

		const bool didAllSucceed = allSucceeded.load();

		if (!didAllSucceed)
		{
			return false;
		}

		const bool isCancelRequested = IsCancelRequested(options);

		return !isCancelRequested;
	}
} // namespace

namespace render
{
	u32 FullMipCount(u32 width, u32 height)
	{
		u32 levels = 1;

		for (u32 size = std::max(width, height); size > 1; size >>= 1)
		{
			++levels;
		}

		return levels;
	}

	bool CanBlockCompress(u32 width, u32 height)
	{
		return width >= TEXTURE_BLOCK_DIMENSION && height >= TEXTURE_BLOCK_DIMENSION && width % TEXTURE_BLOCK_DIMENSION == 0 &&
			height % TEXTURE_BLOCK_DIMENSION == 0;
	}

	TextureFormat ChooseTextureFormat(const TextureCodecSupport& support, TextureRole role, bool isSrgb, u32 width, u32 height)
	{
		const bool isColor = isSrgb && role == TextureRole::COLOR;
		// The sRGB variant of a colour image; BC5 and BC4 have none (never chosen for COLOR).
		const TextureFormat rgba8 = isColor ? TextureFormat::RGBA8_SRGB : TextureFormat::RGBA8;
		const TextureFormat bc7 = isColor ? TextureFormat::BC7_SRGB : TextureFormat::BC7;
		const TextureFormat astc = isColor ? TextureFormat::ASTC_4X4_SRGB : TextureFormat::ASTC_4X4;

		if (!CanBlockCompress(width, height))
		{
			return rgba8;
		}

		switch (role)
		{
			case TextureRole::NORMAL:
				if (support.m_HasBC5)
				{
					return TextureFormat::BC5;
				}

				if (support.m_HasASTC4x4)
				{
					return astc;
				}

				return support.m_HasBC7 ? bc7 : rgba8;
			case TextureRole::SINGLE_CHANNEL:
				if (support.m_HasBC4)
				{
					return TextureFormat::BC4;
				}

				if (support.m_HasASTC4x4)
				{
					return astc;
				}

				return support.m_HasBC7 ? bc7 : rgba8;
			case TextureRole::COLOR:
			case TextureRole::DATA:
				if (support.m_HasBC7)
				{
					return bc7;
				}

				return support.m_HasASTC4x4 ? astc : rgba8;
		}

		return rgba8;
	}

	std::vector<TextureRole> ClassifyModelImages(const ModelAsset& model)
	{
		std::vector<u32> usage(model.m_Images.size(), 0);
		const auto mark = [&](u32 image, u32 bit)
		{
			if (image < usage.size())
			{
				usage[image] |= bit;
			}
		};

		for (const ModelMaterial& material : model.m_Materials)
		{
			for (u32 slot = 0; slot < PBR_TEXTURE_SLOT_COUNT; ++slot)
			{
				// metallic-roughness, specular, clearcoat and roughness stay four-channel data
				u32 use = USE_DATA;

				if (slot == PBR_SLOT_BASE_COLOR || slot == PBR_SLOT_EMISSIVE || slot == PBR_SLOT_SPECULAR_COLOR ||
					slot == PBR_SLOT_SHEEN)
				{
					use = USE_COLOR;
				}
				else if (slot == PBR_SLOT_NORMAL || slot == PBR_SLOT_CLEARCOAT_NORMAL)
				{
					use = USE_NORMAL;
				}
				else if (slot == PBR_SLOT_OCCLUSION)
				{
					use = USE_OCCLUSION;
				}

				mark(PBRSlotOf(material, slot).m_Image, use);
			}
		}

		std::vector<TextureRole> roles(model.m_Images.size(), TextureRole::DATA);

		for (size_t i = 0; i < roles.size(); ++i)
		{
			if (usage[i] == USE_NORMAL)
			{
				roles[i] = TextureRole::NORMAL;
			}
			else if (usage[i] == USE_OCCLUSION)
			{
				roles[i] = TextureRole::SINGLE_CHANNEL;
			}
			else
			{
				roles[i] = model.m_Images[i].m_IsSrgb ? TextureRole::COLOR : TextureRole::DATA;
			}
		}

		return roles;
	}

	std::vector<MipImage> BuildMipChain(const u8* rgba, u32 width, u32 height, TextureRole role, bool isSrgb)
	{
		std::vector<MipImage> chain;

		if (rgba == nullptr || width == 0 || height == 0)
		{
			return chain;
		}

		const u32 levels = FullMipCount(width, height);
		chain.reserve(levels);
		MipImage base;
		base.m_Width = width;
		base.m_Height = height;
		base.m_Rgba.assign(rgba, rgba + static_cast<size_t>(width) * height * CHANNEL_COUNT);
		chain.push_back(std::move(base));

		for (u32 level = 1; level < levels; ++level)
		{
			chain.push_back(Downsample(chain.back(), role, isSrgb));
		}

		return chain;
	}

	bool CompressTexture(
		std::span<const u8> rgba,
		u32 width,
		u32 height,
		TextureRole role,
		TextureFormat format,
		const CompressOptions& options,
		CompressedTexture& result
	)
	{
		result = {};

		if (IsCancelRequested(options))
		{
			return false;
		}

		// The size is checked against the bytes handed over, in u64: a short buffer or a size no device holds never reaches a read.
		const u64 imageBytes = RGBAImageBytes(width, height);

		const bool isImageSizeValid = IsRGBAInputValid(width, height, rgba.size());

		if (!isImageSizeValid)
		{
			return false;
		}

		const bool isUncompressed = format == TextureFormat::RGBA8 || format == TextureFormat::RGBA8_SRGB;

		const bool canBlockCompress = IsBlockCompressed(format) && CanBlockCompress(width, height);

		if (!isUncompressed && !canBlockCompress)
		{
			return false;
		}

		result.m_Format = format;
		result.m_Role = role;
		result.m_Width = width;
		result.m_Height = height;
		// Encoder state for this call only: one slot per job-system thread, plus one for a calling thread outside the system.
		const u32 encoderSlotCount = options.m_Jobs != nullptr ? jobs::ScratchSlotCount(*options.m_Jobs) + 1 : 1;
		TextureEncoderContexts encoderContexts;
		PrepareTextureEncoderContexts(encoderContexts, format, role, options.m_Quality, encoderSlotCount);

		u64 totalBytes = 0;
		u32 mipWidth = width;
		u32 mipHeight = height;
		const u32 mipCount = FullMipCount(width, height);

		for (u32 index = 0; index < mipCount; ++index)
		{
			CompressedLevel level;
			level.m_Width = mipWidth;
			level.m_Height = mipHeight;
			level.m_Offset = totalBytes;
			level.m_Size = TextureLevelBytes(format, mipWidth, mipHeight);
			totalBytes += level.m_Size;
			result.m_Levels.push_back(level);
			mipWidth = std::max(1u, mipWidth / 2);
			mipHeight = std::max(1u, mipHeight / 2);
		}

		// The whole chain must be addressable too: a 32-bit process would cut the size of the output buffer short.
		if (totalBytes > MAX_ADDRESSABLE_BYTES)
		{
			result = {};

			return false;
		}

		result.m_Data.resize(static_cast<size_t>(totalBytes));
		MipImage mip;
		mip.m_Width = width;
		mip.m_Height = height;
		mip.m_Rgba.assign(rgba.begin(), rgba.begin() + static_cast<std::ptrdiff_t>(imageBytes));

		for (u32 index = 0; index < mipCount; ++index)
		{
			if (IsCancelRequested(options))
			{
				result = {};

				return false;
			}

			u8* destination = result.m_Data.data() + result.m_Levels[index].m_Offset;

			if (!IsBlockCompressed(format))
			{
				std::memcpy(destination, mip.m_Rgba.data(), mip.m_Rgba.size());
			}
			else if (!EncodeLevelBlocks(encoderContexts, encoderSlotCount, options, format, mip, destination))
			{
				result = {};

				return false;
			}

			if (index + 1 < mipCount)
			{
				mip = Downsample(mip, role, IsSRGBFormat(format));
			}
		}

		return true;
	}

	bool DecompressLevel(const CompressedTexture& texture, u32 level, std::vector<u8>& rgba)
	{
		if (level >= texture.m_Levels.size())
		{
			return false;
		}

		const CompressedLevel& info = texture.m_Levels[level];

		if (info.m_Width == 0 || info.m_Height == 0 || info.m_Offset > texture.m_Data.size() ||
			info.m_Size > texture.m_Data.size() - info.m_Offset)
		{
			return false;
		}

		const u64 pixelCount = static_cast<u64>(info.m_Width) * info.m_Height;

		if (pixelCount > std::numeric_limits<size_t>::max() / CHANNEL_COUNT)
		{
			return false;
		}

		const size_t rgbaBytes = static_cast<size_t>(pixelCount * CHANNEL_COUNT);
		const u64 expectedEncodedBytes = TextureLevelBytes(texture.m_Format, info.m_Width, info.m_Height);

		if (expectedEncodedBytes == 0 || info.m_Size != expectedEncodedBytes)
		{
			return false;
		}

		rgba.assign(rgbaBytes, 0);
		const u8* source = texture.m_Data.data() + info.m_Offset;

		if (!IsBlockCompressed(texture.m_Format))
		{
			if (info.m_Size != rgba.size())
			{
				return false;
			}

			std::memcpy(rgba.data(), source, rgba.size());

			return true;
		}

		return DecodeLevel(texture.m_Format, texture.m_Role, source, info.m_Size, info.m_Width, info.m_Height, rgba.data());
	}

	f64 PeakSignalToNoise(const u8* expected, const u8* actual, u64 pixelCount, u32 channelMask)
	{
		f64 squaredError = 0.0;
		u64 samples = 0;

		for (u64 pixel = 0; pixel < pixelCount; ++pixel)
		{
			for (u32 c = 0; c < CHANNEL_COUNT; ++c)
			{
				if ((channelMask & (1u << c)) != 0)
				{
					const f64 difference = static_cast<f64>(expected[pixel * 4 + c]) - static_cast<f64>(actual[pixel * 4 + c]);

					squaredError += difference * difference;
					++samples;
				}
			}
		}

		if (samples == 0 || squaredError == 0.0)
		{
			return IDENTICAL_PSNR;
		}

		const f64 meanSquaredError = squaredError / static_cast<f64>(samples);

		return 10.0 * std::log10(static_cast<f64>(CHANNEL_MAX) * CHANNEL_MAX / meanSquaredError);
	}
} // namespace render
