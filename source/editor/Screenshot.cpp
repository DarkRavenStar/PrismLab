// source/editor/Screenshot.cpp
// Screenshot: SDL_RenderReadPixels, drop the alpha channel, SDL_SavePNG (SDL's own PNG writer, no extra dependency).
#include "editor/Screenshot.h"

#include "SDL3/SDL.h"

#include "core/Log.h"

namespace editor
{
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
    const bool saved = SDL_SavePNG(rgb, path);
    if (!saved)
    {
        CORE_LOG_ERROR("screenshot: SDL_SavePNG(%s) failed: %s", path, SDL_GetError());
    }
    SDL_DestroySurface(rgb);
    return saved;
}
}  // namespace editor
