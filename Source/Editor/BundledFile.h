// Source/Editor/BundledFile.h
// Reads a bundled file (a tour, an example material, a showcase asset): from the file system, and on Android and HarmonyOS
// from the package.
// USAGE: std::string text; if (editor::ReadBundledText("tours/node_editor_basics.tour.json", text)) { ... }
// A phone has no files next to the executable: Tools/Android.py and Tools/OHOS.py pack Source/Editor/Tours as tours/,
// Examples as examples/ and Assets as models/, and SDL_LoadFile reads a relative path from the package (as it does for fonts
// and shaders).
// Who calls it: Tour.cpp (ReadTourFile), MaterialXFile.cpp (ImportMaterialXFile), ModelViewerPanel.cpp (the asset list).

#pragma once

#include <string>

#include "Platform/FileRead.h"

#if defined(__ANDROID__) || defined(__OHOS__)
#include "SDL3/SDL.h"
#endif

namespace editor
{
	// True when the whole file was read into `text`. A path that is not a file, or a read error, gives false.
	[[nodiscard]] inline bool ReadBundledText(const char* path, std::string& text)
	{
		if (platform::TryReadWholeFile(path, text))
		{
			return true;
		}
#if defined(__ANDROID__) || defined(__OHOS__)
		// The repository folder is Examples/, the packaged one is examples: a path naming the first reads the second.
		std::string assetPath = path;

		if (assetPath.rfind("Examples/", 0) == 0)
		{
			assetPath[0] = 'e';
		}

		size_t size = 0;
		void* loaded = SDL_LoadFile(assetPath.c_str(), &size);

		if (loaded != nullptr)
		{
			text.assign(static_cast<const char*>(loaded), size);
			SDL_free(loaded);

			return true;
		}
#endif
		return false;
	}
} // namespace editor
