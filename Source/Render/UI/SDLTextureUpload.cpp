// Source/Render/UI/SDLTextureUpload.cpp
// RGBA8 pixels to an SDL_Texture.

#include "SDLTextureUpload.h"

#include <cstring>

#include "SDL3/SDL.h"

namespace
{
	// SDL_GetRendererName of SDL's SDL_GPU renderer
	constexpr const char* GPU_RENDERER_NAME = "gpu";

	// Shared body of both public wrappers; `retiredTexture` is null for the immediate-destroy variant.
	bool WrapSDLGPUTextureImpl
	(
		SDL_Renderer* renderer,
		SDL_Texture*& texture,
		SDL_Texture** retiredTexture,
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
			const SDL_GPUTexture* wrapped = static_cast<const SDL_GPUTexture*>
			(
				SDL_GetPointerProperty(SDL_GetTextureProperties(texture), SDL_PROP_TEXTURE_GPU_TEXTURE_POINTER, nullptr)
			);

			float currentWidth = 0.0f;
			float currentHeight = 0.0f;
			SDL_GetTextureSize(texture, &currentWidth, &currentHeight);

			if (wrapped == gpuTexture && static_cast<u32>(currentWidth) == width && static_cast<u32>(currentHeight) == height)
			{
				return true; // already shows that texture: nothing to do
			}

			if (retiredTexture != nullptr)
			{
				render::RetireSDLTexture(texture, *retiredTexture);
			}
			else
			{
				SDL_DestroyTexture(texture); // an external GPU texture is not released with its wrapper
				texture = nullptr;
			}
		}

		const SDL_PropertiesID properties = SDL_CreateProperties();
		SDL_SetPointerProperty(properties, SDL_PROP_TEXTURE_CREATE_GPU_TEXTURE_POINTER, gpuTexture);
		SDL_SetNumberProperty(properties, SDL_PROP_TEXTURE_CREATE_FORMAT_NUMBER, SDL_PIXELFORMAT_RGBA32);

		SDL_SetNumberProperty(properties, SDL_PROP_TEXTURE_CREATE_ACCESS_NUMBER, SDL_TEXTUREACCESS_STATIC);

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
} // namespace

namespace render
{
	bool UploadRGBAToSDLTexture(SDL_Renderer* renderer, SDL_Texture*& texture, const u8* rgba, u32 width, u32 height)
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

	bool UploadRGBAToSDLTextureDeferringOld
	(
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
				RetireSDLTexture(texture, retiredTexture);
			}
		}

		return UploadRGBAToSDLTexture(renderer, texture, rgba, width, height);
	}

	void ReleaseRetiredSDLTexture(SDL_Texture*& retiredTexture)
	{
		if (retiredTexture != nullptr)
		{
			SDL_DestroyTexture(retiredTexture);
			retiredTexture = nullptr;
		}
	}

	void RetireSDLTexture(SDL_Texture*& texture, SDL_Texture*& retiredTexture)
	{
		if (texture != nullptr)
		{
			ReleaseRetiredSDLTexture(retiredTexture);
			retiredTexture = texture;
			texture = nullptr;
		}
	}

	bool WrapSDLGPUTexture(SDL_Renderer* renderer, SDL_Texture*& texture, SDL_GPUTexture* gpuTexture, u32 width, u32 height)
	{
		return WrapSDLGPUTextureImpl(renderer, texture, nullptr, gpuTexture, width, height);
	}

	bool WrapSDLGPUTextureDeferringOld
	(
		SDL_Renderer* renderer,
		SDL_Texture*& texture,
		SDL_Texture*& retiredTexture,
		SDL_GPUTexture* gpuTexture,
		u32 width,
		u32 height
	)
	{
		return WrapSDLGPUTextureImpl(renderer, texture, &retiredTexture, gpuTexture, width, height);
	}

	SDL_GPUDevice* GetSDLRendererGPUDevice(SDL_Renderer* renderer)
	{
		if (renderer == nullptr)
		{
			return nullptr;
		}

		const char* name = SDL_GetRendererName(renderer);

		if (name == nullptr)
		{
			return nullptr;
		}

		const bool isGpuRenderer = std::strcmp(name, GPU_RENDERER_NAME) == 0;

		if (!isGpuRenderer)
		{
			return nullptr;
		}

		return static_cast<SDL_GPUDevice*>
		(
			SDL_GetPointerProperty(SDL_GetRendererProperties(renderer), SDL_PROP_RENDERER_GPU_DEVICE_POINTER, nullptr)
		);
	}
} // namespace render
