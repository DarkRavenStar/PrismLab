// Source/Render/ModelImages.h
// Preparation and upload of model images, shared by GPU renderers.

#pragma once

#include <vector>

#include "Device.h"
#include "ModelShowcase.h"
#include "TextureCache.h"

namespace render
{
	[[nodiscard]] TextureHandle CreateModelImageTexture
	(
		Device& device,
		const ModelImage& image,
		TextureRole role,
		const std::string& cacheDirectory,
		const TextureCodecSupport& support,
		const CompressOptions& options,
		const PreparedModelImage* ready = nullptr
	);

	// Uploads every image of the showcase models, so the bindless forward shader samples them.
	//
	// How it works:
	//   - One texture per image, role from ClassifyModelImages: colour images sRGB, the others linear.
	//   - It replaces the image numbers in the scene's material records by bindless heap indices.
	//   - `textures` receives the uploaded textures (NO handle for an image that did not decode).
	//
	// Errors:
	//   - Returns false, and changes nothing, when the device has no bindless tier or an upload fails.
	//   - The caller then does not draw the showcase.
	//
	// Who calls it: it opens and submits a frame of its own for the copies, so call it outside a frame.
	bool UploadShowcaseTextures
	(
		Device& device,
		StressScene& scene,
		const std::vector<const ModelAsset*>& models,
		const ShowcaseTextures& showcase,
		jobs::JobSystem* jobs,
		std::vector<TextureHandle>& textures
	);
} // namespace render
