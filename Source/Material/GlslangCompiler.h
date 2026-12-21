// Source/Material/GlslangCompiler.h
// In-process HLSL to Vulkan SPIR-V. No threads are started; the caller owns scheduling.

#pragma once

#include <string>
#include <vector>

#include "Core/BasicTypes.h"

namespace material
{
	struct ShaderRequest;

	struct GlslangCompileOutput
	{
		bool m_IsOk = false;
		std::vector<u8> m_Blob{};
		std::string m_Message{};
	};

	bool IsGlslangBuilt();

	// "glslang-<major>.<minor>.<patch>[-<flavor>]" from the linked library (glslang::GetVersion);
	// empty when glslang is not built.
	const std::string& GlslangVersionText();

	// Accepts SPIR-V requests with vertex or fragment profiles; failures leave the blob empty.
	GlslangCompileOutput CompileGlslang(const ShaderRequest& request);
} // namespace material
