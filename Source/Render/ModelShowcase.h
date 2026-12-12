// Source/Render/ModelShowcase.h
// The model showcase: many copies of loaded models (glTF assets) in the stress scene's lattice, so the GPU-driven path draws
// real meshes with real material factors instead of five primitives. Host-free. The result is a StressScene, so every tool and
// test that takes a stress scene (cull paths, benchmarks, screenshots) takes the showcase too.
// Textures are not part of it: the tables carry colour, metallic and roughness per material (the viewer, ModelViewer.h, is the
// place for textured models); SDL GPU has no bindless texture tables, see Docs/Benchmarks/Render.md. A textured material gets the mean of its
// base colour and metallic-roughness textures as its factors; each image is reduced once and shared by every material, tint variant
// and copy that reads it.

#pragma once

#include <vector>

#include "ModelAsset.h"
#include "StressScene.h"

namespace render
{
	// Fills `scene` (meshes, materials, instances, camera) with copies of `models`: copy k uses model k % models.size(), the
	// position and yaw of the k-th stress instance, and tint variant (stress material index % desc.m_MaterialVariantCount) of its
	// model's materials. Each model is scaled to about one unit and centred first. Returns false when `models` is empty or a pool
	// (meshes, materials) is full.
	bool CreateModelShowcase
	(
		StressScene& scene,
		const std::vector<const ModelAsset*>& models,
		const StressDesc& desc,
		f32 aspect,
		core::Allocator allocator = core::HeapAllocator()
	);
} // namespace render
