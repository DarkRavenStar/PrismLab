// Source/Editor/Screenshot.h
// Screenshot of what the renderer just drew (the `--screenshot` mode): read back the frame and write a PNG.
#pragma once

struct SDL_Renderer;

namespace editor
{
    // Reads the current render target of `renderer` (call after rendering, before presenting) and writes a PNG.
bool SaveScreenshot(SDL_Renderer* renderer, const char* path);
}  // namespace editor
