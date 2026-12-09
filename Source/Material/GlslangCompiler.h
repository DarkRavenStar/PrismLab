// In-process HLSL to Vulkan SPIR-V. No threads are started; the caller owns scheduling.

#pragma once

#include <string>
#include <vector>

#include "Core/BasicTypes.h"
#include "Material/ShaderService.h"

namespace material
{
	struct GlslangCompileOutput
	{
		bool m_IsOk = false;
		std::vector<u8> m_Blob{};
		std::string m_Message{};
	};

	bool IsGlslangBuilt();

	GlslangCompileOutput CompileGlslang(const ShaderRequest& request);
} // namespace material
