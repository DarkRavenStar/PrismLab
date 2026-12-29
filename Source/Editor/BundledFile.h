// Source/Editor/BundledFile.h
// Reads a bundled file (a tour, an example material, a showcase asset).
//
// Where it reads from:
//   - The file system.
//   - On Android and OpenHarmony/HarmonyOS also the package.
//
// USAGE: std::string text; if (editor::ReadBundledText("Tours/NodeEditorBasics.tour.json", text)) { ... }
//
// How it works on a phone:
//   - A phone has no files next to the executable.
//   - Tools/Android.py and Tools/OHOS.py pack Source/Editor/Tours as Tours/, Examples as Examples/ and Assets as Models/.
//   - SDL_LoadFile reads a relative path from the package (as it does for fonts and shaders).
//
// Who calls it: Tour.cpp (ReadTourFile), MaterialXFile.cpp (ImportMaterialXFile), ModelViewerPanel.cpp (the asset list).

#pragma once

#include <string>

#include "Platform/FileRead.h"

#if defined(__ANDROID__) || defined(__OHOS__)
#include "SDL3/SDL.h"
#endif

namespace editor
{
	// Tours, materials and lists are far smaller; a larger file is refused before it is read into memory.
	inline constexpr u64 MAXIMUM_BUNDLED_TEXT_BYTES = 64ull << 20;

	// True when the whole file was read into `text`. A path that is not a file, a read error or a file above the limit gives
	// false.
	[[nodiscard]] inline bool ReadBundledText(const char* path, std::string& text)
	{
		const platform::PlatformStatus status = platform::ReadWholeFile(path, text, MAXIMUM_BUNDLED_TEXT_BYTES);

		if (status == platform::PlatformStatus::OK)
		{
			return true;
		}

		if (status == platform::PlatformStatus::OUT_OF_MEMORY)
		{
			return false; // too large: the package reader below has no limit
		}
#if defined(__ANDROID__) || defined(__OHOS__)
		size_t size = 0;
		void* loaded = SDL_LoadFile(path, &size);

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
