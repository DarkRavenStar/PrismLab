// Source/Render/ShaderBlobs.h
// The one place that reads compiled shader blobs from disk (tools/compile_shaders.py writes <Shader>.<Entry>.spv and
// <Shader>.<Entry>.dxil into the shader folder next to the executable). Renderer, culler, particles, model viewer, MSDF text and the
// editor's text host all go through these two functions; none keeps a loader of its own.
#pragma once

#include <vector>

#include "Core/BasicTypes.h"

namespace render
{
	// Reads `<directory>/<fileName>` whole into `out` (replacing its contents). False, with `out` untouched, when the file cannot be read.
	bool ReadShaderBlob(const char* directory, const char* fileName, std::vector<u8>& out);

	// Reads the SPIR-V and DXIL blobs of one entry point: `<directory>/<shader>.<entry>.spv` and `.dxil`
	// (for example shader "Particles", entry "CSSimulate"). False when either is missing.
	bool ReadShaderBlobPair(
		const char* directory,
		const char* shader,
		const char* entry,
		std::vector<u8>& spirv,
		std::vector<u8>& dxil
	);
} // namespace render
