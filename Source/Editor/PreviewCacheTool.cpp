// Source/Editor/PreviewCacheTool.cpp
// Generate the shipped material previews without a GPU or window.

#include <cstdio>
#include <filesystem>
#include <memory>
#include <string>
#include <vector>

#include "Editor/MaterialDocument.h"
#include "Material/ShaderCache.h"
#include "Platform/ProcessArguments.h"
#include "Render/MaterialProgram.h"

namespace
{
	// The bundled PBR example and the empty material each need cached shaders.
	constexpr int PREVIEW_SCENE_COUNT = 2;

	bool QueryAndStoreShader
	(
		material::ShaderService& service,
		const char* cacheDirectory,
		const material::ShaderRequest& request,
		material::ShaderResult& shader
	)
	{
		const bool isQueried = material::QueryShader(service, request.m_Key, request.m_Target, &shader);

		if (!isQueried)
		{
			return false;
		}

		if (shader.m_State != material::ShaderState::READY)
		{
			return false;
		}

		const bool isStored = material::StorePortableShader(cacheDirectory, request, shader.m_Blob);

		return isStored;
	}

	// Compiles and stores the vertex and pixel shader of preview scene `scene`; false, with a message, when one fails.
	bool StorePreviewScene(material::ShaderService& service, const char* cacheDirectory, int scene)
	{
		std::unique_ptr<editor::IDocument> document;

		if (scene == 0)
		{
			document = editor::MakeMaterialScene("pbr");
		}
		else
		{
			document = editor::MakeNewMaterialDocument();
		}

		if (!document)
		{
			return false;
		}

		document->Update();
		const editor::MaterialResult* result = document->Material();

		if (result == nullptr)
		{
			return false;
		}

		const bool isHlslEmpty = result->m_Hlsl.empty();

		if (!result->m_IsOk || isHlslEmpty)
		{
			return false;
		}

		const char* entries[] = { "VSLit", "MaterialPS" };
		const char* profiles[] = { "vs_6_0", "ps_6_0" };

		for (u32 part = 0; part < 2; ++part)
		{
			material::ShaderRequest request;
			request.m_Key.m_Part = part;
			request.m_Hlsl = render::WrapMaterialHLSL(result->m_Hlsl, result->m_AlphaMode);
			request.m_EntryPoint = entries[part];
			request.m_Profile = profiles[part];
			material::SubmitShader(service, request);
			material::ShaderResult shader;

			const bool isStored = QueryAndStoreShader(service, cacheDirectory, request, shader);

			if (!isStored)
			{
				std::fprintf(stderr, "preview cache: %s: %s\n", entries[part], shader.m_Error.c_str());

				return false;
			}
		}

		return true;
	}
} // namespace

int main(int argc, char** argv)
{
	const std::vector<std::string> arguments = platform::ReadUTF8Arguments(argc, argv);

	if (arguments.size() != 2)
	{
		std::fprintf(stderr, "usage: PrismLabPreviewCache <output-directory>\n");

		return 2;
	}

	const char* const cacheDirectory = arguments[1].c_str();
	std::error_code error;
	std::filesystem::create_directories(reinterpret_cast<const char8_t*>(cacheDirectory), error);

	if (error)
	{
		std::fprintf(stderr, "cannot create preview cache directory\n");

		return 1;
	}

	material::ShaderService* service = material::ShaderServiceCreate({}, nullptr);

	if (service == nullptr)
	{
		return 1;
	}

	bool ok = true;

	for (int scene = 0; scene < PREVIEW_SCENE_COUNT && ok; ++scene)
	{
		ok = StorePreviewScene(*service, cacheDirectory, scene);
	}

	material::ShaderServiceDestroy(service);

	return ok ? 0 : 1;
}
