// Source/Render/UI/SdlTextureUpload.cpp
// RGBA8 pixels to an SDL_Texture.
#include "SdlTextureUpload.h"

#include <cstring>

#include "SDL3/SDL.h"

namespace
{
	// SDL_GetRendererName of SDL's SDL_GPU renderer
	constexpr const char* GPU_RENDERER_NAME = "gpu";
} // namespace

namespace render
{
	bool UploadRgbaToSdlTexture(
		SDL_Renderer* renderer,
		SDL_Texture*& texture,
		const u8* rgba,
		u32 width,
		u32 height
	)
	{
		float currentWidth = 0.0f;
		float currentHeight = 0.0f;

		if (texture != nullptr)
		{
			SDL_GetTextureSize(texture, &currentWidth, &currentHeight);

			if (static_cast<u32>(currentWidth) != width ||
				static_cast<u32>(currentHeight) != height)
			{
				SDL_DestroyTexture(texture);
				texture = nullptr;
			}
		}

		if (texture == nullptr)
		{
			texture = SDL_CreateTexture
			(
				renderer,
				SDL_PIXELFORMAT_RGBA32,
				SDL_TEXTUREACCESS_STATIC,
				static_cast<int>(width),
				static_cast<int>(height)
			);

			if (texture == nullptr)
			{
				return false;
			}

			SDL_SetTextureBlendMode(texture, SDL_BLENDMODE_NONE);
		}

		return SDL_UpdateTexture(texture, nullptr, rgba, static_cast<int>(width * 4));
	}

	bool UploadRgbaToSdlTextureDeferringOld(
		SDL_Renderer* renderer,
		SDL_Texture*& texture,
		SDL_Texture*& retiredTexture,
		const u8* rgba,
		u32 width,
		u32 height
	)
	{
		if (texture != nullptr)
		{
			float currentWidth = 0.0f;
			float currentHeight = 0.0f;
			SDL_GetTextureSize(texture, &currentWidth, &currentHeight);

			if (static_cast<u32>(currentWidth) != width ||
				static_cast<u32>(currentHeight) != height)
			{
				ReleaseRetiredSdlTexture(retiredTexture);
				retiredTexture = texture;
				texture = nullptr;
			}
		}

		return UploadRgbaToSdlTexture(renderer, texture, rgba, width, height);
	}

	void ReleaseRetiredSdlTexture(SDL_Texture*& retiredTexture)
	{
		if (retiredTexture != nullptr)
		{
			SDL_DestroyTexture(retiredTexture);
			retiredTexture = nullptr;
		}
	}

	bool WrapSdlGpuTexture(
		SDL_Renderer* renderer,
		SDL_Texture*& texture,
		SDL_GPUTexture* gpuTexture,
		u32 width,
		u32 height
	)
	{
		if (renderer == nullptr || gpuTexture == nullptr || width == 0 || height == 0)
		{
			return false;
		}

		if (texture != nullptr)
		{
			const SDL_GPUTexture* wrapped =
				static_cast<const SDL_GPUTexture*>(SDL_GetPointerProperty
				(
					SDL_GetTextureProperties(texture),
					SDL_PROP_TEXTURE_GPU_TEXTURE_POINTER,
					nullptr
				));

			float currentWidth = 0.0f;
			float currentHeight = 0.0f;
			SDL_GetTextureSize(texture, &currentWidth, &currentHeight);

			if (wrapped == gpuTexture && static_cast<u32>(currentWidth) == width &&
				static_cast<u32>(currentHeight) == height)
			{
				return true; // already shows that texture: nothing to do
			}

			SDL_DestroyTexture(texture); // an external GPU texture is not released with its wrapper
			texture = nullptr;
		}

		const SDL_PropertiesID properties = SDL_CreateProperties();
		SDL_SetPointerProperty(properties, SDL_PROP_TEXTURE_CREATE_GPU_TEXTURE_POINTER, gpuTexture);
		SDL_SetNumberProperty
		(
			properties,
			SDL_PROP_TEXTURE_CREATE_FORMAT_NUMBER,
			SDL_PIXELFORMAT_RGBA32
		);

		SDL_SetNumberProperty
		(
			properties,
			SDL_PROP_TEXTURE_CREATE_ACCESS_NUMBER,
			SDL_TEXTUREACCESS_STATIC
		);

		SDL_SetNumberProperty(properties, SDL_PROP_TEXTURE_CREATE_WIDTH_NUMBER, width);
		SDL_SetNumberProperty(properties, SDL_PROP_TEXTURE_CREATE_HEIGHT_NUMBER, height);
		texture = SDL_CreateTextureWithProperties(renderer, properties);
		SDL_DestroyProperties(properties);

		if (texture == nullptr)
		{
			return false;
		}

		SDL_SetTextureBlendMode(texture, SDL_BLENDMODE_NONE);

		return true;
	}

	SDL_GPUDevice* GetSdlRendererGpuDevice(SDL_Renderer* renderer)
	{
		if (renderer == nullptr)
		{
			return nullptr;
		}

		const char* name = SDL_GetRendererName(renderer);

		if (name == nullptr || std::strcmp(name, GPU_RENDERER_NAME) != 0)
		{
			return nullptr;
		}

		return static_cast<SDL_GPUDevice*>(SDL_GetPointerProperty
		(
			SDL_GetRendererProperties(renderer),
			SDL_PROP_RENDERER_GPU_DEVICE_POINTER,
			nullptr
		));
	}
} // namespace render
