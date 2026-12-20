// Source/Editor/BundledFile.h
// Reads a bundled text file (a tour, an example material): from the file system, and on Android from the APK assets.
// USAGE: std::string text; if (editor::ReadBundledText("tours/node_editor_basics.tour.json", text)) { ... }
// Android has no files next to the executable: Tools/Android.py packs Source/Editor/Tours into assets/tours and Examples into
// assets/examples, and SDL_LoadFile reads a relative path from the APK assets (as it does for fonts and shaders).
// Who calls it: Tour.cpp (ReadTourFile), MaterialXFile.cpp (ImportMaterialXFile).

#pragma once

#include <string>

#include "Platform/FileRead.h"

#if defined(__ANDROID__)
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
#if defined(__ANDROID__)
		// The repository folder is Examples/, the APK folder is assets/examples: a path naming the first reads the second.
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
