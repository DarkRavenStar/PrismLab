// Source/Render/MipFilter.cpp
// The texel filter shared by both mip chains; see MipFilter.h.

#include "MipFilter.h"

#include <algorithm>
#include <cmath>

namespace
{
	constexpr f32 CHANNEL_MAX = 255.0f;
	constexpr u32 COLOR_CHANNEL_COUNT = 3; // red, green, blue; alpha is the fourth
	constexpr u32 ALPHA_CHANNEL = 3;
	constexpr f32 NORMAL_MIN_LENGTH = 1e-6f; // a mean shorter than this has no direction
	constexpr f32 NORMAL_UNIT_TO_UNSIGNED = 0.5f; // [-1, 1] <-> [0, 1] is x * 0.5 + 0.5, and the other way x * 2 - 1
	constexpr f32 NORMAL_UNSIGNED_TO_UNIT = 2.0f;

	// How one texture is filtered, chosen once per call from the role and the colour space and not per texel.
	enum class MipFilterMode : u8
	{
		PLAIN, // DATA and SINGLE_CHANNEL: the plain weighted mean of the stored values
		NORMAL, // the plain mean, renormalised to unit length
		COLOR_LINEAR, // colour stored as it is, weighted by alpha where alpha differs
		COLOR_SRGB, // COLOR_LINEAR with the colour averaged in linear light
		OPAQUE_SRGB, // the plain mean, with the colour averaged in linear light
	};

	constexpr MipFilterMode GetMipFilterMode(render::TextureRole role, bool isSrgb)
	{
		switch (role)
		{
			case render::TextureRole::COLOR: return isSrgb ? MipFilterMode::COLOR_SRGB : MipFilterMode::COLOR_LINEAR;
			case render::TextureRole::OPAQUE_COLOR: return isSrgb ? MipFilterMode::OPAQUE_SRGB : MipFilterMode::PLAIN;
			case render::TextureRole::NORMAL: return MipFilterMode::NORMAL;
			default: return MipFilterMode::PLAIN;
		}
	}

	constexpr bool IsColorMode(MipFilterMode mode)
	{
		return mode == MipFilterMode::COLOR_LINEAR || mode == MipFilterMode::COLOR_SRGB;
	}

	constexpr bool IsLinearLightMode(MipFilterMode mode)
	{
		return mode == MipFilterMode::COLOR_SRGB || mode == MipFilterMode::OPAQUE_SRGB;
	}

	// The weighted sums over one footprint, per channel in [0, 1] (sRGB colour decoded to linear light when asked).
	struct FootprintSums
	{
		f32 m_Plain[render::MIP_CHANNEL_COUNT] = {}; // sum of weight * value
		f32 m_ColorByAlpha[COLOR_CHANNEL_COUNT] = {}; // sum of weight * alpha * value (COLOR modes only)
		f32 m_AlphaWeight = 0.0f; // sum of weight * alpha (COLOR modes only)
		u8 m_MinAlpha = 255; // COLOR modes only
		u8 m_MaxAlpha = 0; // COLOR modes only
	};

	u8 ToByte(f32 unit)
	{
		return static_cast<u8>(std::lround(std::clamp(unit, 0.0f, 1.0f) * CHANNEL_MAX));
	}

	// Adds one source texel with `weight` into `sums`; only the COLOR modes take the alpha sums.
	template <MipFilterMode MODE>
	inline void AccumulateTexel
	(
		const u8* texel,
		f32 weight,
		const std::array<f32, core::SRGB_DECODE_TABLE_SIZE>& decode,
		FootprintSums& sums
	)
	{
		constexpr bool isColor = IsColorMode(MODE);
		constexpr bool isLinearLight = IsLinearLightMode(MODE);
		[[maybe_unused]] const f32 alpha = static_cast<f32>(texel[ALPHA_CHANNEL]) / CHANNEL_MAX; // read by the COLOR modes

		const f32 colorWeight = isColor ? weight * alpha : 0.0f; // the colour sums stay 0 in the other modes

		if constexpr (isColor)
		{
			sums.m_AlphaWeight += weight * alpha;
			sums.m_MinAlpha = std::min(sums.m_MinAlpha, texel[ALPHA_CHANNEL]);
			sums.m_MaxAlpha = std::max(sums.m_MaxAlpha, texel[ALPHA_CHANNEL]);
		}

		for (u32 c = 0; c < render::MIP_CHANNEL_COUNT; ++c)
		{
			const bool decodeChannel = isLinearLight && c < COLOR_CHANNEL_COUNT;
			const f32 value = decodeChannel ? decode[texel[c]] : static_cast<f32>(texel[c]) / CHANNEL_MAX;
			sums.m_Plain[c] += weight * value;

			if (c < COLOR_CHANNEL_COUNT)
			{
				sums.m_ColorByAlpha[c] += colorWeight * value;
			}
		}
	}

	// Rewrites the colour bytes of `destination` as the unit-length normal of the averaged stored values `average`; a
	// near-zero mean leaves the bytes as they are.
	void RenormalizeNormalTexel(const f32 (&average)[render::MIP_CHANNEL_COUNT], u8* destination)
	{
		f32 vector[COLOR_CHANNEL_COUNT];

		for (u32 c = 0; c < COLOR_CHANNEL_COUNT; ++c)
		{
			vector[c] = average[c] * NORMAL_UNSIGNED_TO_UNIT - 1.0f; // the mean of the stored values -> [-1, 1]
		}

		const f32 length = std::sqrt(vector[0] * vector[0] + vector[1] * vector[1] + vector[2] * vector[2]);

		if (!(length > NORMAL_MIN_LENGTH)) // also skips a NaN
		{
			return;
		}

		for (u32 c = 0; c < COLOR_CHANNEL_COUNT; ++c)
		{
			destination[c] = ToByte(vector[c] / length * NORMAL_UNIT_TO_UNSIGNED + NORMAL_UNIT_TO_UNSIGNED);
		}
	}

	// The product of two footprint weights in 64 bits: a total of two odd sizes past 65535 does not fit 32 bits.
	f32 ProductAsFloat(u32 first, u32 second)
	{
		return static_cast<f32>(static_cast<u64>(first) * second);
	}

	// The one filter body: the texel of the next level whose footprint is `rows` x `columns`.
	template <MipFilterMode MODE>
	inline void FilterTexel
	(
		const u8* source,
		u32 sourceWidth,
		const render::MipFootprint& rows,
		const render::MipFootprint& columns,
		const std::array<f32, core::SRGB_DECODE_TABLE_SIZE>& decode,
		u8* destination
	)
	{
		constexpr bool isColor = IsColorMode(MODE);
		constexpr bool isLinearLight = IsLinearLightMode(MODE);
		FootprintSums sums;

		for (u32 dy = 0; dy < rows.m_Count; ++dy)
		{
			for (u32 dx = 0; dx < columns.m_Count; ++dx)
			{
				const size_t texelIndex = static_cast<size_t>(rows.m_First + dy) * sourceWidth + columns.m_First + dx;
				const f32 weight = ProductAsFloat(rows.m_Weights[dy], columns.m_Weights[dx]);
				AccumulateTexel<MODE>(&source[texelIndex * render::MIP_CHANNEL_COUNT], weight, decode, sums);
			}
		}

		// Colour follows alpha only where alpha differs inside the footprint; a footprint of equal alpha is the plain mean.
		const bool isAlphaWeighted = isColor && sums.m_MinAlpha != sums.m_MaxAlpha;
		const f32 totalWeight = ProductAsFloat(rows.m_TotalWeight, columns.m_TotalWeight);
		f32 average[render::MIP_CHANNEL_COUNT];

		for (u32 c = 0; c < render::MIP_CHANNEL_COUNT; ++c)
		{
			const bool isColorChannel = c < COLOR_CHANNEL_COUNT;
			average[c] = (isAlphaWeighted && isColorChannel)
				? sums.m_ColorByAlpha[c] / sums.m_AlphaWeight
				: sums.m_Plain[c] / totalWeight;
			destination[c] = (isLinearLight && isColorChannel) ? core::LinearToSRGB8(average[c]) : ToByte(average[c]);
		}

		if constexpr (MODE == MipFilterMode::NORMAL)
		{
			RenormalizeNormalTexel(average, destination);
		}
	}

	// Row `y` of the next level in one mode: the footprint of the row is taken once, the texels follow it.
	template <MipFilterMode MODE>
	void FilterRow
	(
		const u8* source,
		u32 sourceWidth,
		u32 sourceHeight,
		u32 y,
		u32 destinationWidth,
		const std::array<f32, core::SRGB_DECODE_TABLE_SIZE>& decode,
		u8* destinationRow
	)
	{
		const render::MipFootprint rows = render::GetMipFootprint(sourceHeight, y);

		for (u32 x = 0; x < destinationWidth; ++x)
		{
			const render::MipFootprint columns = render::GetMipFootprint(sourceWidth, x);
			u8* destination = &destinationRow[static_cast<size_t>(x) * render::MIP_CHANNEL_COUNT];
			FilterTexel<MODE>(source, sourceWidth, rows, columns, decode, destination);
		}
	}
} // namespace

namespace render
{
	void FilterMipTexel
	(
		const u8* source,
		u32 sourceWidth,
		const MipFootprint& rows,
		const MipFootprint& columns,
		TextureRole role,
		bool isSrgb,
		const std::array<f32, core::SRGB_DECODE_TABLE_SIZE>& decode,
		u8* destination
	)
	{
		switch (GetMipFilterMode(role, isSrgb))
		{
			case MipFilterMode::COLOR_SRGB:
				FilterTexel<MipFilterMode::COLOR_SRGB>(source, sourceWidth, rows, columns, decode, destination);
				break;
			case MipFilterMode::COLOR_LINEAR:
				FilterTexel<MipFilterMode::COLOR_LINEAR>(source, sourceWidth, rows, columns, decode, destination);
				break;
			case MipFilterMode::OPAQUE_SRGB:
				FilterTexel<MipFilterMode::OPAQUE_SRGB>(source, sourceWidth, rows, columns, decode, destination);
				break;
			case MipFilterMode::NORMAL:
				FilterTexel<MipFilterMode::NORMAL>(source, sourceWidth, rows, columns, decode, destination);
				break;
			case MipFilterMode::PLAIN:
				FilterTexel<MipFilterMode::PLAIN>(source, sourceWidth, rows, columns, decode, destination);
				break;
		}
	}

	void FilterMipLevelRow
	(
		const u8* source,
		u32 sourceWidth,
		u32 sourceHeight,
		u32 y,
		u32 destinationWidth,
		TextureRole role,
		bool isSrgb,
		const std::array<f32, core::SRGB_DECODE_TABLE_SIZE>& decode,
		u8* destinationRow
	)
	{
		switch (GetMipFilterMode(role, isSrgb))
		{
			case MipFilterMode::COLOR_SRGB:
				FilterRow<
					MipFilterMode::COLOR_SRGB>(source, sourceWidth, sourceHeight, y, destinationWidth, decode, destinationRow);

				break;
			case MipFilterMode::COLOR_LINEAR:
				FilterRow<MipFilterMode::COLOR_LINEAR>
				(
					source,
					sourceWidth,
					sourceHeight,
					y,
					destinationWidth,
					decode,
					destinationRow
				);

				break;
			case MipFilterMode::OPAQUE_SRGB:
				FilterRow<
					MipFilterMode::OPAQUE_SRGB>(source, sourceWidth, sourceHeight, y, destinationWidth, decode, destinationRow);

				break;
			case MipFilterMode::NORMAL:
				FilterRow<
					MipFilterMode::NORMAL>(source, sourceWidth, sourceHeight, y, destinationWidth, decode, destinationRow);

				break;
			case MipFilterMode::PLAIN:
				FilterRow<MipFilterMode::PLAIN>(source, sourceWidth, sourceHeight, y, destinationWidth, decode, destinationRow);
				break;
		}
	}
} // namespace render
