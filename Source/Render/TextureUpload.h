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

	// Creates a sampled-only texture with all mip levels of `texture` and queues their upload (needs a frame, like every upload).
	// Returns an invalid handle when the device cannot create it; the caller then keeps its default texture.
	[[nodiscard]] TextureHandle CreateTextureFromCompressed
	(
		Device& device,
		const CompressedTexture& texture,
		const char* debugName
	);
} // namespace render
