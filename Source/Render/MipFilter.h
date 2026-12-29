// Source/Render/MipFilter.h
// The one texel filter of both mip chains, so the RGBA8 fallback and the compressor's input give the same bytes.
//
// How it works:
//   - The chains are BuildImageMipChain in ModelAsset.h and BuildMipChain in TextureCompression.h.
//   - It reads the footprint of one texel of the next level (MipFootprint.h) and writes that texel.
//
// Roles:
//   - COLOR: sRGB colour is averaged in linear light. Alpha is the plain weighted mean.
//     Where the alpha of the footprint differs, colour is weighted by alpha.
//     So the (usually black) colour of transparent texels does not bleed into the level.
//   - NORMAL: the mean of the stored vectors is renormalised to unit length (a near-zero mean leaves the stored bytes).
//   - DATA and SINGLE_CHANNEL: every channel is the plain weighted mean of the stored values.
//
// Calls:
//   - FilterMipTexel (one texel) and FilterMipLevelRow (one row of a level) run the same body.
//   - The body is built once per role in MipFilter.cpp.
//   - The role is chosen once per call, so a row costs no per-texel role test.
//   - The alpha weighting is only accumulated for COLOR.

#pragma once

#include <array>

#include "MipFootprint.h"
#include "TextureRole.h"

#include "Core/BasicTypes.h"
#include "Core/SRGBConversion.h"

namespace render
{
	inline constexpr u32 MIP_CHANNEL_COUNT = 4; // RGBA8

	// Writes MIP_CHANNEL_COUNT bytes at `destination`: the texel of the next level whose footprint is `rows` x `columns` of
	// `source`, an RGBA8 level `sourceWidth` texels wide. `isSrgb` marks sRGB-encoded colour (it applies to the COLOR role only).
	// `decode` is core::SRGBDecodeTable(), looked up once by the caller so parallel jobs only read it.
	// No production code calls this: the mip chains use FilterMipLevelRow. It stays as the reference single-texel entry
	// that the tests check the row entry against.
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
	);

	// Writes row `y` (below max(1, sourceHeight / 2)) of the next level: `destinationWidth` (max(1, sourceWidth / 2)) texels
	// of MIP_CHANNEL_COUNT bytes at `destinationRow`, each the same bytes FilterMipTexel gives for that texel. This is the
	// entry the mip chains call per row; the other arguments are those of FilterMipTexel.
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
	);
} // namespace render
