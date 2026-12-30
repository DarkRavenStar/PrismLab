// Source/Editor/BundledModel.h
// Imports a .glb or .gltf that may be a file or a part of an Android or OpenHarmony/HarmonyOS package (Models/...).
//
// USAGE: if (!editor::ImportBundledGLTF(path, model, report)) { show report.m_Error; }
//
// How it works:
//   - A path the file system does not know is read with SDL_LoadFile, which looks into the package.
//   - A bundled .glb holds its textures and buffers itself.
//   - SDL_GetPathInfo cannot tell the two apart: it also answers for package files.
//
// Who calls it: ModelLoad.cpp, ModelViewerGPU.cpp.

#pragma once

#include <filesystem>
#include <system_error>

#include "SDL3/SDL.h"

#include "Render/GLTFImport.h"

namespace editor
{
	[[nodiscard]] inline bool ImportBundledGLTF
	(
		const char* path,
		render::ModelAsset& model,
		render::GLTFReport& report,
		const render::GLTFImportOptions& options = {}
	)
	{
		std::error_code error;
		const std::filesystem::path filePath(reinterpret_cast<const char8_t*>(path));
		const bool isFile = std::filesystem::exists(filePath, error);

		if (!isFile)
		{
			size_t size = 0;
			void* bytes = SDL_LoadFile(path, &size);

			if (bytes != nullptr)
			{
				const bool isImported =
					render::ImportGLTFMemory(static_cast<const u8*>(bytes), size, "", model, report, options);

				SDL_free(bytes);

				return isImported;
			}
		}

		// a file, or nothing at all: the file import says what is wrong
		return render::ImportGLTFFile(path, model, report, options);
	}
} // namespace editor
