// Generate the shipped material previews without a GPU or window.
#include <cstdio>
#include <filesystem>

#include "Editor/MaterialDocument.h"
#include "Material/ShaderCache.h"
#include "Render/MaterialProgram.h"

int main(int argc, char** argv)
{
	if (argc != 2)
	{
		std::fprintf(stderr, "usage: prismlab_preview_cache <output-directory>\n");

		return 2;
	}

	std::error_code error;
	std::filesystem::create_directories(argv[1], error);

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

	for (int scene = 0; scene < 2 && ok; ++scene)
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
			ok = false;
			break;
		}

		document->Update();
		const editor::MaterialResult* result = document->Material();

		if (result == nullptr || !result->m_IsOk || result->m_Hlsl.empty())
		{
			ok = false;
			break;
		}

		const char* entries[] = { "VSLit", "MaterialPS" };
		const char* profiles[] = { "vs_6_0", "ps_6_0" };

		for (u32 part = 0; part < 2; ++part)
		{
			material::ShaderRequest request;
			request.m_Key.m_Part = part;
			request.m_Hlsl = render::WrapMaterialHLSL(result->m_Hlsl);
			request.m_EntryPoint = entries[part];
			request.m_Profile = profiles[part];
			material::SubmitShader(*service, request);
			material::ShaderResult shader;

			if (!material::QueryShader(*service, request.m_Key, request.m_Target, &shader) ||
				shader.m_State != material::ShaderState::READY ||
				!material::StorePortableShader(argv[1], request, shader.m_Blob))
			{
				std::fprintf
				(
					stderr,
					"preview cache: %s: %s\n",
					entries[part],
					shader.m_Error.c_str()
				);

				ok = false;
				break;
			}
		}
	}

	material::ShaderServiceDestroy(service);

	return ok ? 0 : 1;
}
