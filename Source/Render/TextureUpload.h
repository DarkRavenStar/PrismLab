// Source/Render/TextureUpload.h
// The GPU side of texture compression: the device probe -> TextureCodecSupport and the upload of a
// CompressedTexture. The choice itself lives in ChooseTextureFormat (TextureCompression.h); this file only reports what
// the device can sample, so the native Vulkan backend (later) fills the same struct and nothing else changes.

#pragma once

#include "Device.h"
#include "TextureCompression.h"

namespace render
{
	// What the device samples, from the probe in CreateDevice (SDL_GPUTextureSupportsFormat today).
	TextureCodecSupport QueryTextureCodecSupport(const Capabilities& capabilities);

	// How many of the top mip levels of a chain that starts at width x height to leave out so that the first one kept has no side
	// larger than `maxSide`; a model image then still loads on a device whose limit (Capabilities::m_MaxTextureSide) is below the
	// image, at a lower resolution. The chain has `levelCount` levels; at least the last one is always kept.
	[[nodiscard]] constexpr u32 TopLevelsToDrop(u32 width, u32 height, u32 levelCount, u32 maxSide)
	{
		u32 drop = 0;

		while (drop + 1 < levelCount && (width > maxSide || height > maxSide))
		{
			width = width > 1 ? width / 2 : 1;
			height = height > 1 ? height / 2 : 1;
			++drop;
		}

		return drop;
	}

	// Creates a sampled-only texture with all mip levels of `texture` and queues their upload (needs a frame, like every upload).
	// Returns an invalid handle when the device cannot create it; the caller then keeps its default texture.
	[[nodiscard]] TextureHandle CreateTextureFromCompressed
	(
		Device& device,
		const CompressedTexture& texture,
		const char* debugName
	);
} // namespace render
