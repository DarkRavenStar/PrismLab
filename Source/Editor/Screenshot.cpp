// Source/Editor/Screenshot.cpp
// Screenshot: SDL_RenderReadPixels, drop the alpha channel, encode with SDL's own PNG writer (no extra dependency) and
// replace the file in one step.

#include "Editor/Screenshot.h"

#include "SDL3/SDL.h"

#include "Core/Log.h"
#include "Platform/FileWrite.h"

namespace editor
{
	bool SavePNGFile(SDL_Surface* picture, const char* path)
	{
		// Encoded in memory first: SDL_SavePNG truncates the old file, and a full disk then leaves a part of the new one.
		SDL_IOStream* memory = SDL_IOFromDynamicMem();

		if (memory == nullptr)
		{
			CORE_LOG_ERROR("PNG encoding for %s failed: %s", path, SDL_GetError());

			return false;
		}

		const bool isEncoded = SDL_SavePNG_IO(picture, memory, false);

		if (!isEncoded)
		{
			CORE_LOG_ERROR("PNG encoding for %s failed: %s", path, SDL_GetError());
			SDL_CloseIO(memory);

			return false;
		}

		const void* bytes =
			SDL_GetPointerProperty(SDL_GetIOProperties(memory), SDL_PROP_IOSTREAM_DYNAMIC_MEMORY_POINTER, nullptr);

		const Sint64 size = SDL_TellIO(memory);
		platform::PlatformStatus status = platform::PlatformStatus::IO_ERROR;
		const bool hasBytes = bytes != nullptr && size > 0;

		if (hasBytes)
		{
			const std::span<const u8> encoded(static_cast<const u8*>(bytes), static_cast<std::size_t>(size));
			status = platform::WriteFileAtomically(path, encoded, platform::FailedReplaceOp::REMOVE_TEMPORARY);
		}

		SDL_CloseIO(memory);

		if (status != platform::PlatformStatus::OK)
		{
			CORE_LOG_ERROR("PNG %s not written: %s", path, platform::GetPlatformStatusName(status));
		}

		return status == platform::PlatformStatus::OK;
	}

	bool SaveScreenshot(SDL_Renderer* renderer, const char* path)
	{
		SDL_Surface* raw = SDL_RenderReadPixels(renderer, nullptr);

		if (!raw)
		{
			CORE_LOG_ERROR("screenshot: SDL_RenderReadPixels failed: %s", SDL_GetError());

			return false;
		}

		SDL_Surface* rgb = SDL_ConvertSurface(raw, SDL_PIXELFORMAT_RGB24);
		SDL_DestroySurface(raw);

		if (!rgb)
		{
			CORE_LOG_ERROR("screenshot: surface conversion failed: %s", SDL_GetError());

			return false;
		}

		const bool saved = SavePNGFile(rgb, path);
		SDL_DestroySurface(rgb);

		return saved;
	}
} // namespace editor
