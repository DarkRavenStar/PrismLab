// Source/Render/ModelShowcase.h
// The model showcase: many copies of loaded models (glTF assets) in the stress scene's lattice, so the GPU-driven path draws
// real meshes with real material factors instead of five primitives.
//
// Use:
//   - Host-free.
//   - The result is a StressScene, so every tool and test that takes a stress scene takes the showcase too.
//   - That covers cull paths, benchmarks and screenshots.
//
// Textures:
//   - CreateModelShowcase stays host-free, so it only numbers the images a material reads (ShowcaseTextures).
//   - It writes that number into the material's texture fields.
//   - UploadShowcaseTextures (ModelImages.h) uploads the images through the shared model image helper.
//   - It replaces the numbers by bindless heap indices.
//
// Limits:
//   - The textures need the native Vulkan bindless tier.
//   - Without it the upload fails and the showcase is not drawn (there is no stand-in colour).

#pragma once

#include <vector>

#include "ModelAsset.h"
#include "StressScene.h"

namespace render
{
	// An image a showcase material reads: image `m_Image` of model `m_Model` (an index into the `models` list).
	struct ShowcaseImage
	{
		u32 m_Model = 0;
		u32 m_Image = 0;
	};

	// Every image of every model, in model order; a material's texture field holds an index into m_Images until
	// UploadShowcaseTextures turns it into a bindless heap index.
	struct ShowcaseTextures
	{
		std::vector<ShowcaseImage> m_Images;
	};

	// One line for each thing the showcase does not draw of the materials of `model`: alpha modes, back faces, transmission,
	// the extra layers, the placement of textures and uneven scales. It draws base colour, metallic, roughness, normal,
	// occlusion and emission, solid and single-sided.
	std::vector<std::string> FindShowcaseLosses(const ModelAsset& model);

	// Fills `scene` (meshes, materials, instances, camera) with copies of `models`.
	//
	// Copy k:
	//   - Uses model k % models.size().
	//   - Takes the position and yaw of the k-th stress instance.
	//   - Takes tint variant (stress material index % desc.m_MaterialVariantCount) of its model's materials.
	//
	// Details:
	//   - Each model is scaled to about one unit and centred first.
	//   - Returns false when `models` is empty or a pool (meshes, materials) is full.
	//   - With `textures` the materials carry texture numbers (see ShowcaseTextures), without it they carry factors only.
	bool CreateModelShowcase
	(
		StressScene& scene,
		const std::vector<const ModelAsset*>& models,
		const StressDesc& desc,
		f32 aspect,
		core::Allocator allocator = core::HeapAllocator(),
		ShowcaseTextures* textures = nullptr
	);
} // namespace render
