// source/render/ui/SdlTextureUpload.cpp
// RGBA8 pixels to an SDL_Texture.
#include "SdlTextureUpload.h"

#include <SDL3/SDL.h>

namespace render
{
bool UploadRgbaToSdlTexture(SDL_Renderer* renderer, SDL_Texture*& texture, const u8* rgba, u32 width, u32 height)
{
    float currentWidth = 0.0f;
    float currentHeight = 0.0f;
    if (texture != nullptr)
    {
        SDL_GetTextureSize(texture, &currentWidth, &currentHeight);
        if (static_cast<u32>(currentWidth) != width || static_cast<u32>(currentHeight) != height)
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
}  // namespace render
