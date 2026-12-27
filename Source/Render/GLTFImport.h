// Source/Render/GLTFImport.h
// Guide: Docs/Learn/06-AssetImport.md
// glTF 2.0 importer (.gltf, .glb, embedded or external buffers and images) on cgltf and stb_image. Host-free: it produces a
// ModelAsset (ModelAsset.h) and never touches the GPU, so it is tested on every compiler.
//
// What is imported: triangle primitives (positions, normals, first UV set, indices; missing normals are computed flat), the
// metallic-roughness material with its five textures, the glTF samplers (wrap and filter modes), UV sets 0 and 1, alpha modes,
// KHR_texture_transform, KHR_materials_emissive_strength / ior / specular / clearcoat / transmission / volume / sheen, the scene's node hierarchy flattened into
// world transforms, the file's copyright text, KHR_lights_punctual lights (ModelAsset::m_Lights). What is not (reported in
// GLTFReport::m_Warnings, never a failure): skins, animations, morph targets, cameras, sparse accessors beyond what cgltf
// unpacks, EXT_mesh_gpu_instancing, KHR_materials_iridescence / anisotropy / unlit, specular-glossiness materials,
// any other extension the file names, non-triangle primitives, images in formats stb_image cannot decode (KTX2, WebP).
//
// Colour space: an image that colour slots read is sRGB (ModelImage::m_IsSrgb). When data slots read the same image too,
// they get a linear copy of it, appended to ModelAsset::m_Images after the file's own images. Two textures the shader reads through
// one slot (sheen colour + roughness, transmission + thickness) in two different images get one packed image, appended the same way.
//
// Compressed geometry: EXT_meshopt_compression buffer views are decoded (GLTFMeshopt.h) unless
// GLTFImportOptions::m_AreMeshoptViewsDecoded is false.
//
// What is refused: a file whose extensionsRequired lists an extension this importer does not implement (for example
// KHR_draco_mesh_compression), as the glTF specification asks; the error names the extension. A
// primitive whose accessors cannot be read in full (a buffer without data) is skipped with a warning. External files (buffers
// and images) are read only from the model's folder and below: a URI that climbs out with "..", or is absolute, a UNC path
// or another scheme, is not read (a buffer: the import fails; an image: a warning). Images larger than
// MAX_DECODED_IMAGE_PIXELS (ImageDecode.h) are refused from their header, before any pixel memory is allocated.
//
// Mirrored nodes: an instance whose world transform has a negative determinant is marked ModelInstance::m_IsMirrored (its
// triangles' winding is reversed on screen).
//
// Tangents: a TANGENT attribute (VEC4) is imported as is; a primitive whose material has a normal texture and no tangents gets
// MikkTSpace tangents (GLTFImportOptions::m_AreTangentsGenerated), which splits vertices at seams before the mesh optimisation.
//
// Mesh optimisation: unless GLTFImportOptions::m_IsMeshOptimized is false, every primitive gets its triangles reordered for the
// GPU vertex cache and its vertices for the vertex fetch (same triangles, so the picture does not change), and optionally LOD
// levels (ModelPrimitive::m_Lods); the figures are in GLTFReport::m_MeshOptimization.
//
// Parallel decoding: images are decoded one task each on the job system the caller passes in GLTFImportOptions (the importer
// never creates threads or reads a global); without one they decode one after the other. The result is identical either way.

#pragma once

#include <atomic>
#include <string>
#include <vector>

#include "MeshOptimize.h"
#include "ModelAsset.h"
#include "Tangents.h"

#include "Core/Allocator.h"
#include "Core/BasicTypes.h"
#include "Jobs/JobSystem.h"

namespace render
{
	struct GLTFReport
	{
		std::string m_Error; // empty on success
		// tangents made with MikkTSpace for normal-mapped primitives that had none
		TangentReport m_Tangents;
		// vertex cache and fetch figures before and after, LOD levels made (when optimised)
		OptimizeReport m_MeshOptimization;
		std::vector<std::string> m_Warnings;
	};

	// The most pixel memory one import may hold: RGBA8, the file's images and the copies made from them. A small file can name
	// one large picture many times, so a file over it is refused. The largest sample model takes 528 MiB.
#if defined(__ANDROID__) || defined(__OHOS__)
	constexpr u64 MAX_IMPORTED_IMAGE_BYTES = u64{ 1 } << 30; // a phone kills the app not far above this
#else
	constexpr u64 MAX_IMPORTED_IMAGE_BYTES = u64{ 4 } << 30;
#endif

	// Largest .gltf, .glb or buffer file that is read into memory: a .glb states its length in 32 bits.
	inline constexpr u64 MAX_MODEL_FILE_BYTES = u64{ 4 } << 30;

	struct GLTFImportOptions
	{
		// Memory for cgltf, source file bytes, image decoding and temporary attribute/normal/conversion buffers.
		// Must be thread-safe: image and primitive jobs share it. These allocations are freed before import returns.
		// ModelAsset's persistent vectors still use the global heap.
		core::Allocator m_Allocator = core::HeapAllocator();
		// image decoding and mesh optimisation run on it when set (the app's job system); null = inline
		jobs::JobSystem* m_Jobs = nullptr;
		// MikkTSpace tangents for normal-mapped primitives without a TANGENT attribute (Tangents.h)
		bool m_AreTangentsGenerated = true;
		// reorder triangles and vertices with meshoptimizer after the import (MeshOptimize.h)
		bool m_IsMeshOptimized = true;
		// a file whose images need more pixel memory than this is refused
		u64 m_MaxImageBytes = MAX_IMPORTED_IMAGE_BYTES;
		// what the optimisation does; set m_LodCount to also build simplified levels
		MeshOptimizeOptions m_MeshOptions = {};
		// EXT_meshopt_compression (GLTFMeshopt.h); false refuses a file that requires it
		bool m_AreMeshoptViewsDecoded = true;
		// Set from any thread to give the import up: checked before each image and each primitive; the import then fails.
		const std::atomic<bool>* m_Cancel = nullptr;
	};

	// Reads `path` (a .gltf or .glb); external files are looked up next to it.
	bool ImportGLTFFile(const char* path, ModelAsset& model, GLTFReport& report, const GLTFImportOptions& options = {});

	// Reads a .glb or .gltf held in memory; `baseDirectory` resolves external files (may be empty when everything is embedded).
	bool ImportGLTFMemory
	(
		const u8* data,
		u64 size,
		const char* baseDirectory,
		ModelAsset& model,
		GLTFReport& report,
		const GLTFImportOptions& options = {}
	);
} // namespace render
