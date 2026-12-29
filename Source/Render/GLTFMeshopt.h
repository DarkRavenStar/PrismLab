// Source/Render/GLTFMeshopt.h
// EXT_meshopt_compression for the glTF importer (GLTFImport.cpp), on the vendored meshoptimizer decoders.
//
// How it works:
//   - Each compressed buffer view that has no uncompressed bytes gets its decoded bytes (cgltf_buffer_view::data).
//   - So everything that reads the view afterwards reads it like any other.
//   - A view whose buffer holds the uncompressed fallback bytes is left as it is.
//
// Memory and jobs:
//   - The decoded bytes come from the cgltf_data's memory callbacks (cgltf_free releases them).
//   - The work lists come from the allocator the caller passes.
//   - One task per compressed view on the caller's job system, inline without one; the result is the same.
//
// Safety:
//   - The file is untrusted: ranges, sizes and sparse indices read from decoded bytes are checked.
//   - The decoded total is limited, because a small file can declare any size.

#pragma once

#include "Core/Allocator.h"
#include "Core/BasicTypes.h"
#include "Jobs/JobSystem.h"

struct cgltf_data;

namespace render
{
	inline constexpr const char* MESHOPT_EXTENSION_NAME = "EXT_meshopt_compression";

	// Most bytes the compressed views of one file may decode to, all together (1 GiB).
	inline constexpr u64 MAX_MESHOPT_DECODED_BYTES = u64{ 1 } << 30;

	enum class MeshoptDecodeStatus : u8
	{
		OK,
		INVALID_VIEW,
		TOO_LARGE,
		OUT_OF_MEMORY,
		CORRUPT_STREAM,
		SPARSE_INDEX_OUT_OF_RANGE,
	};

	// What went wrong, for an error message.
	const char* MeshoptDecodeStatusText(MeshoptDecodeStatus status);

	// `gltf` must have its buffers loaded and have passed cgltf_validate (it checks each view's mode, filter and stride).
	[[nodiscard]] MeshoptDecodeStatus DecodeMeshoptViews
	(
		cgltf_data& gltf,
		core::Allocator allocator,
		jobs::JobSystem* jobSystem
	);
} // namespace render
