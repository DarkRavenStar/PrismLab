// source/render/GltfImport.h
// glTF 2.0 importer (.gltf, .glb, embedded or external buffers and images) on cgltf and stb_image. Host-free: it produces a
// ModelAsset (ModelAsset.h) and never touches the GPU, so it is tested on every compiler.
//
// What is imported: triangle primitives (positions, normals, first UV set, indices; missing normals are computed), the
// metallic-roughness material with its five textures, the glTF samplers (wrap and filter modes), UV sets 0 and 1, alpha modes,
// KHR_texture_transform, KHR_materials_emissive_strength / ior / specular / clearcoat, the scene's node hierarchy flattened into
// world transforms, the file's copyright text, KHR_lights_punctual lights (ModelAsset::m_Lights). What is not (reported in
// GltfReport::m_Warnings, never a failure): skins, animations, morph targets, cameras, sparse accessors beyond what cgltf
// unpacks, KHR_materials_transmission / volume / sheen / iridescence / anisotropy / unlit, specular-glossiness materials,
// non-triangle primitives, images in formats stb_image cannot decode (KTX2, WebP).
//
// Parallel decoding: images are decoded one task each on the job system the caller passes in GltfImportOptions (the importer
// never creates threads or reads a global); without one they decode one after the other. The result is identical either way.
#pragma once

#include <string>
#include <vector>

#include <core/BasicTypes.h>
#include <jobs/JobSystem.h>

#include "ModelAsset.h"

namespace render
{
struct GltfReport
{
    std::string m_Error;  // empty on success
    std::vector<std::string> m_Warnings;
};

struct GltfImportOptions
{
    jobs::JobSystem* m_Jobs = nullptr;  // image decoding runs on it when set (the app's job system); null = inline
};

// Reads `path` (a .gltf or .glb); external files are looked up next to it.
bool ImportGltfFile(const char* path, ModelAsset& model, GltfReport& report, const GltfImportOptions& options = {});

// Reads a .glb or .gltf held in memory; `baseDirectory` resolves external files (may be empty when everything is embedded).
bool ImportGltfMemory(const u8* data, u64 size, const char* baseDirectory, ModelAsset& model, GltfReport& report, const GltfImportOptions& options = {});
}  // namespace render
