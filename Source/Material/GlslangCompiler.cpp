// Source/Material/GlslangCompiler.cpp
// HLSL compilation through glslang. Each call owns its shader and program; initialization is process-wide.

#include "Material/GlslangCompiler.h"

#include "Material/ShaderService.h"

#ifdef PRISMLAB_HAS_GLSLANG
#include <cstring>
#include <limits>
#include <mutex>

#include <SPIRV/GlslangToSpv.h>
#include <glslang/Public/ResourceLimits.h>
#include <glslang/Public/ShaderLang.h>

namespace
{
	std::once_flag g_GlslangOnce;
	bool g_GlslangReady = false;
} // namespace
#endif

namespace material
{
	bool IsGlslangBuilt()
	{
#ifdef PRISMLAB_HAS_GLSLANG
		return true;
#else
		return false;
#endif
	}

	const std::string& GlslangVersionText()
	{
#ifdef PRISMLAB_HAS_GLSLANG
		static const std::string text = []()
		{
			const glslang::Version version = glslang::GetVersion();
			std::string result = "glslang-";
			result += std::to_string(version.major) + "." + std::to_string(version.minor) + "." +
				std::to_string(version.patch);

			if (version.flavor != nullptr && version.flavor[0] != '\0')
			{
				result += "-";
				result += version.flavor;
			}

			return result;
		}();

		return text;
#else
		static const std::string empty;

		return empty;
#endif
	}

#ifdef PRISMLAB_HAS_GLSLANG
	// Checks the request and picks the stage; false (with `output.m_Message` set) when glslang cannot compile it.
	static bool PrepareGlslangRequest(const ShaderRequest& request, EShLanguage& stage, GlslangCompileOutput& output)
	{
		if (request.m_Target != ShaderTarget::SPIRV)
		{
			output.m_Message = "glslang supports SPIR-V only";

			return false;
		}

		if (request.m_Profile.starts_with("vs_"))
		{
			stage = EShLangVertex;
		}
		else if (request.m_Profile.starts_with("ps_"))
		{
			stage = EShLangFragment;
		}
		else
		{
			output.m_Message = "glslang supports vertex and fragment profiles only";

			return false;
		}

		if (request.m_Hlsl.size() > static_cast<size_t>(std::numeric_limits<int>::max()))
		{
			output.m_Message = "HLSL source is too large";

			return false;
		}

		// Keep glslang initialized for the lifetime of the process: services and concurrent calls can overlap.
		std::call_once
		(
			g_GlslangOnce,
			[] { g_GlslangReady = glslang::InitializeProcess(); }
		);

		if (!g_GlslangReady)
		{
			output.m_Message = "glslang initialization failed";

			return false;
		}

		return true;
	}

	// Parses, links and converts the HLSL of a checked request to SPIR-V.
	static void RunGlslang(const ShaderRequest& request, EShLanguage stage, GlslangCompileOutput& output)
	{
		glslang::TShader shader(stage);
		const char* source = request.m_Hlsl.data();
		const int length = static_cast<int>(request.m_Hlsl.size());
		shader.setStringsWithLengths(&source, &length, 1);
		shader.setEntryPoint(request.m_EntryPoint.c_str());
		shader.setSourceEntryPoint(request.m_EntryPoint.c_str());
		shader.setEnvInput(glslang::EShSourceHlsl, stage, glslang::EShClientVulkan, 100);
		shader.setEnvClient(glslang::EShClientVulkan, glslang::EShTargetVulkan_1_1);
		shader.setEnvTarget(glslang::EShTargetSpv, glslang::EShTargetSpv_1_3);
		// DXC's vk::combinedImageSampler pairs use one combined descriptor per texture slot.
		shader.setTextureSamplerTransformMode(EShTexSampTransUpgradeTextureRemoveSampler);
		const EShMessages messages = static_cast<EShMessages>(EShMsgSpvRules | EShMsgVulkanRules | EShMsgReadHlsl);

		if (!shader.parse(GetDefaultResources(), 100, false, messages))
		{
			output.m_Message = shader.getInfoLog();
			output.m_Message += shader.getInfoDebugLog();

			return;
		}

		glslang::TProgram program;
		program.addShader(&shader);

		if (!program.link(messages))
		{
			output.m_Message = program.getInfoLog();
			output.m_Message += program.getInfoDebugLog();

			return;
		}

		// glslang treats a missing HLSL entry point as a warning and emits an empty shader.
		output.m_Message = program.getInfoLog();
		output.m_Message += program.getInfoDebugLog();

		if (output.m_Message.find("Entry point not found") != std::string::npos)
		{
			return;
		}

		std::vector<u32> words;
		spv::SpvBuildLogger logger;
		glslang::SpvOptions options;
		options.disableOptimizer = true;
		glslang::GlslangToSpv(*program.getIntermediate(stage), words, &logger, &options);
		output.m_Message += logger.getAllMessages();

		if (words.empty())
		{
			if (output.m_Message.empty())
			{
				output.m_Message = "glslang produced no SPIR-V";
			}

			return;
		}

		output.m_Blob.resize(words.size() * sizeof(words[0]));
		std::memcpy(output.m_Blob.data(), words.data(), output.m_Blob.size());
		output.m_IsOk = true;
	}
#endif

	GlslangCompileOutput CompileGlslang(const ShaderRequest& request)
	{
		GlslangCompileOutput output;
#ifdef PRISMLAB_HAS_GLSLANG
		EShLanguage stage = EShLangVertex;

		if (PrepareGlslangRequest(request, stage, output))
		{
			RunGlslang(request, stage, output);
		}
#else
		MARK_UNUSED(request);
		output.m_Message = "glslang is not built";
#endif
		return output;
	}
} // namespace material
