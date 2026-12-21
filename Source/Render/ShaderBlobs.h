// Source/Render/ShaderBlobs.h
// The one place that reads compiled shader blobs from disk (Tools/CompileShaders.py writes <Shader>.<Entry>.spv and
// <Shader>.<Entry>.dxil into the shader folder next to the executable). Renderer, culler, particles, model viewer, MSDF text and the
// editor's text host all go through these three functions; none keeps a loader of its own.

#pragma once

#include <span>
#include <vector>

#include "Core/Allocator.h"
#include "Core/BasicTypes.h"

namespace render
{
	// Owns the selected format's bytes; destroy with the same allocator used to read them.
	struct ShaderBlobBuffers
	{
		std::span<u8> m_Spirv;
		std::span<u8> m_Dxil;
	};

	void DestroyShaderBlobBuffers(core::Allocator allocator, ShaderBlobBuffers& blobs);

	// Replaces the owned buffers, freeing previous bytes first. Failure leaves both views empty.
	[[nodiscard]] bool ReadShaderBlobForBackend
	(
		const char* directory,
		const char* shader,
		const char* entry,
		bool usesSpirv,
		core::Allocator allocator,
		ShaderBlobBuffers& blobs
	);

	// False leaves out unchanged when the packaged preview shader cannot be read.
	bool ReadPackagedPreviewShader(const char* fileName, std::vector<u8>& out);

	// Reads `<directory>/<fileName>` whole into `out` (replacing its contents). False, with `out` untouched, when the file cannot be read.
	bool ReadShaderBlob(const char* directory, const char* fileName, std::vector<u8>& out);

	// Reads the blob of one entry point that a backend takes (usesSpirv: UsesSPIRVShaders, Device.h):
	// `<directory>/<shader>.<entry>.spv` into `spirv`, or `.dxil` into `dxil` (for example shader "Particles", entry
	// "CSSimulate"). The other vector is emptied and its file is not opened, so both can be handed to a shader or compute
	// pipeline description. False when the needed file is missing.
	bool ReadShaderBlobForBackend
	(
		const char* directory,
		const char* shader,
		const char* entry,
		bool usesSpirv,
		std::vector<u8>& spirv,
		std::vector<u8>& dxil
	);
} // namespace render
